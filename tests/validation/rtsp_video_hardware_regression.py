#!/usr/bin/env python3
"""Verify RTSP startup, in-band H.264 changes, and decoded display aspect ratio."""

import argparse
from contextlib import ExitStack
from fractions import Fraction
from itertools import groupby
import json
import math
import os
from pathlib import Path
import subprocess
import time
from uuid import UUID

from live_camera_rtsp_runtime_regression import (
    NO_WINDOW, loopback_port, publish, require, start, start_relay, stop_owned, write_json,
)


SIZE = (192, 112)
RATE = 8
BEFORE = 44
AFTER = 48
RTP_CLOCK = 90_000
RECORDER_SECONDS = 14
RECORDER_ID = ("loopback-robot", "front")
ARCHIVE_RGB_TOLERANCE = 12
PALETTE = {"red": (253, 0, 0), "blue": (0, 0, 255), "green": (1, 128, 1), "yellow": (253, 253, 0)}
PROFILE_SECONDS = 4
RECOVERY_IDR_COLOR = (253, 0, 253)


def command(args, *, env=None):
    result = subprocess.run(args, env=env, capture_output=True, timeout=30, creationflags=NO_WINDOW)
    require(result.returncode == 0, f"{Path(args[0]).name} failed: {result.stderr.decode(errors='replace')}")
    return result.stdout


def color_delta(first, second):
    return max(abs(left - right) for left, right in zip(first, second, strict=True))


def independent_decode(args, movie, *, clock="1/1000", codec="h264"):
    result = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0",
                                 "-show_entries", "stream=codec_name,time_base:"
                                 "frame=pts,duration,pkt_duration,key_frame,pix_fmt,width,height,pict_type,sample_aspect_ratio",
                                 "-of", "json", movie]))
    pixels = command([args.ffmpeg, "-nostdin", "-v", "error", "-hwaccel", "none", "-i", movie,
                      "-vf", "scale=2:2", "-fps_mode", "passthrough", "-an", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
    require(len(pixels) == len(result["frames"]) * 12, f"{movie.name} FFmpeg and ffprobe frame counts differ")
    require(result["streams"] == [{"codec_name": codec, "time_base": clock}],
            f"{movie.name} does not have the expected codec or clock")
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


def write_profile_clip(args, path, color, profile, pixel, boundary_color=None, *, level=None):
    filters = f"format={pixel}"
    if boundary_color:
        filters += f",drawbox=color={boundary_color}:t=fill:enable='eq(n,0)'"
    encoded = path.with_name(path.stem + "-level-40.mp4") if level == "6.0" else path
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"color=c={color}:s={SIZE[0]}x{SIZE[1]}:r={RATE}",
             "-vf", filters, "-frames:v", str(PROFILE_SECONDS * RATE), "-an", "-c:v", "libx264", "-threads", "1",
             "-pix_fmt", pixel, "-profile:v", profile, "-tune", "zerolatency", "-preset", "veryfast",
             "-bf", "0" if profile == "baseline" else "2", "-g", str(RATE), "-sc_threshold", "0",
             "-x264-params", "repeat-headers=1:open-gop=0:b-adapt=0", "-video_track_timescale", str(RTP_CLOCK),
             *(["-level:v", "4.0"] if level else []), encoded])
    if encoded != path:
        # Preserve the pictures and all codec settings; change only the SPS level.
        command([args.ffmpeg, "-nostdin", "-v", "error", "-i", encoded, "-map", "0:v:0", "-c:v", "copy",
                 "-bsf:v", "h264_metadata=level=60", "-video_track_timescale", str(RTP_CLOCK), path])
    stream, = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_data_hash", "sha256",
                                  "-show_entries", "stream=profile,pix_fmt,extradata_hash" + (",level" if level else ""),
                                  "-of", "json", path]))["streams"]
    expected_profile = {"baseline": "Constrained Baseline", "high": "High", "high444": "High 4:4:4 Predictive"}[profile]
    require(stream.get("profile") == expected_profile and stream.get("pix_fmt") == pixel and stream.get("extradata_hash"),
            f"Unexpected H.264 source parameters: {stream}")
    if level:
        require(stream.get("level") == int(Fraction(level) * 10), f"The source did not retain H.264 level {level}: {stream}")
    return stream


def make_profile_recovery_fixture(args, *, startup=False, level_only=False):
    require(not (startup and level_only), "Level recovery requires a supported initial decoder")
    count = PROFILE_SECONDS * RATE
    tracks = [("green", "high444", "yuv444p", None if startup else "blue"),
              ("red", "high", "yuv420p", "magenta")]
    if not startup:
        tracks.insert(0, ("red", "high", "yuv420p", None))
    if level_only:
        tracks[1] = ("green", "high", "yuv420p", "blue")
    source_parameters = []
    commands = []
    for ordinal, (color, profile, pixel, boundary_color) in enumerate(tracks):
        path = args.output / f"profile-{ordinal}.mp4"
        level = ("4.0", "6.0", "4.0")[ordinal] if level_only else None
        source_parameters.append(write_profile_clip(args, path, color, profile, pixel, boundary_color, level=level))
        commands.extend((f"file {path.name}", f"duration {PROFILE_SECONDS}"))
    if not startup:
        require(source_parameters[0] == source_parameters[2],
                f"Return IDR must have the initial H.264 parameter bytes: {source_parameters}")
    if level_only:
        require([row["level"] for row in source_parameters] == [40, 60, 40]
                and len({row["extradata_hash"] for row in source_parameters}) == 2,
                f"The level-only fixture must change and restore its parameter sets: {source_parameters}")
    concat = args.output / "join.ffconcat"
    concat.write_text("\n".join(("ffconcat version 1.0", *commands)) + "\n", encoding="ascii")
    joined = args.output / "profile-recovery.mkv"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "concat", "-i", concat,
             "-map", "0:v:0", "-c:v", "copy", joined])
    if level_only:
        from video_hardware_runtime_regression import annex_b_h264_sps

        sps = annex_b_h264_sps(args.ffmpeg, joined)
        require([value for value, _ in groupby(nal[3] for nal in sps)] == [40, 60, 40]
                and len({nal[1:3] + nal[4:] for nal in sps}) == 1,
                "The joined RTSP fixture must change only the in-band H.264 level")
    reference = independent_decode(args, joined)
    frames = reference["frames"]
    require(len(frames) == len(tracks) * count, "The joined profile source lost independently decoded frames")
    for index, frame in enumerate(frames):
        ordinal = index // count
        rgb = PALETTE[tracks[ordinal][0]]
        if index % count == 0:
            boundary = tracks[ordinal][3]
            if boundary:
                rgb = RECOVERY_IDR_COLOR if boundary == "magenta" else PALETTE[boundary]
        require(frame["pts"] == index * (1000 // RATE) and bool(frame["key_frame"]) == (index % RATE == 0)
                and (frame["width"], frame["height"]) == SIZE and frame["pix_fmt"] == tracks[ordinal][2]
                and color_delta(frame["rgb"], rgb) <= 4, f"Unexpected profile source frame at {index}: {frame}")
    require(all(any(row["pict_type"] == "B" for row in frames[boundary - 4:boundary])
                for boundary in range(count, len(frames), count)), "Each profile transition needs a reordered outgoing GOP")
    reference["parameterSets"] = source_parameters
    write_json(args.output / "independent-source.json", reference)
    return joined, frames


def capture_h264_level_capability(args):
    from video_hardware_runtime_regression import hardware_settings, vulkan_high_decode_level, vulkan_inventory

    environment = hardware_settings("vulkan", "software", shared_device=args.device)
    device, inventory = vulkan_inventory(args, args.output, "vulkan-level-device", args.device,
                                         environment, show_video=True)
    maximum = vulkan_high_decode_level(Path(inventory).read_text(encoding="utf-8"), args.device)
    require(40 <= maximum < 60,
            f"Level recovery needs H.264 High progressive support between 4.0 and 5.2, got {maximum / 10:.1f}")
    return {"deviceOrdinal": args.device, "device": device, "maximumH264Level": maximum,
            "sourceH264Levels": [40, 60, 40], "inventory": inventory}


def wait_publishers(args, front, rear=None):
    publishers = {"front": front, "rear": rear} if rear is not None else {"front": front}
    log = args.output / "mediamtx.log"
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        require(all(publisher.poll() is None for publisher in publishers.values()),
                "A fixture publisher stopped before opening its path")
        contents = log.read_text(encoding="utf-8", errors="replace")
        if all(f"is publishing to path '{path}'" in contents for path in publishers):
            return
        time.sleep(0.05)
    raise AssertionError("MediaMTX did not open the fixture publisher paths")


def start_probe(stack, args, label, url, backend, *, icd=None):
    if getattr(args, "level_recovery", False):
        from video_hardware_runtime_regression import hardware_settings
        environment = hardware_settings(backend, "software", shared_device=args.device)
    else:
        environment = os.environ.copy()
        environment.update(CONTAINER_VIDEO_DECODE=backend, CONTAINER_VIDEO_DECODE_DEVICE=str(args.device))
    if icd is not None:
        for key in ("VK_ICD_FILENAMES", "VK_ADD_DRIVER_FILES", "VK_LOADER_DRIVERS_SELECT", "VK_LOADER_DRIVERS_DISABLE",
                    "VK_INSTANCE_LAYERS", "VK_LOADER_LAYERS_ENABLE", "VK_LOADER_LAYERS_ALLOW", "VK_LAYER_SETTINGS_PATH",
                    "VK_ADD_LAYER_PATH", "VK_LAYER_PATH"):
            environment.pop(key, None)
        environment.update(VK_DRIVER_FILES=str(icd), VK_LOADER_LAYERS_DISABLE="~implicit~",
                           CONTAINER_VIDEO_DECODE_DEVICE="0")
    return start(stack, args.output, label, [args.media_probe, "--rtsp", url], environment)


def read_probe(path):
    rows = [json.loads(line) for line in path.read_bytes().split(b"\n")[:-1] if line.startswith(b"{")]
    return ([row for row in rows if row["kind"] == "packet"], [row for row in rows if row["kind"] == "frame"])


def probe_stream(args, source, label, backends=("software", "vulkan"), *, recording_backend=None, no_video_icd=None):
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        url = f"rtsp://127.0.0.1:{port}/front"
        publisher = start(stack, args.output, "publisher", [args.ffmpeg, "-nostdin", "-v", "warning", "-re", "-i", source,
                          "-map", "0:v:0", "-c:v", "copy", "-rtsp_transport", "tcp", "-f", "rtsp", url])
        wait_publishers(args, publisher)
        recorder = start_recording(stack, args, url, backend=recording_backend) if recording_backend else None
        probes = {mode: start_probe(stack, args, mode, url, mode) for mode in backends}
        if no_video_icd is not None:
            probes["no-video"] = start_probe(stack, args, "no-video", url, "vulkan", icd=no_video_icd)
        for name, probe in {"publisher": publisher, **probes}.items():
            require(probe.wait(timeout=15) == 0, f"{label} {name} exited with {probe.returncode}; see its log")
        if recorder is not None:
            require(recorder.wait(timeout=RECORDER_SECONDS + 5) == 0, f"{label} recorder failed; see recorder.log")
    return {mode: read_probe(args.output / f"{mode}.log") for mode in probes}


def verify_packet_window(captured, anchors, offsets, idrs, label):
    witnesses, pictures = {}, {}
    end = offsets[-1] + (offsets[1] - offsets[0])
    for mode, (packets, frames) in captured.items():
        anchor = anchors[mode]
        timestamped = [row for row in packets if row["pts"] is not None]
        receive_times = {row["pts"]: row.get("receivedNs") for row in timestamped}
        require(len(timestamped) == len(receive_times), f"{mode} tapped a {label} access unit more than once")
        witnesses[mode] = [(row["pts"] - anchor, row["idr"], row["bytes"], row["payloadHash"]) for row in timestamped
                           if offsets[0] <= row["pts"] - anchor < end]
        pictures[mode] = [row for row in frames if row["pts"] is not None and offsets[0] <= row["pts"] - anchor < end]
        require(sorted(entry[0] for entry in witnesses[mode]) == offsets
                and [entry[0] for entry in witnesses[mode] if entry[1]] == idrs,
                f"{mode} did not tap the complete {label} window")
        actual = [row["pts"] - anchor for row in pictures[mode]]
        require(actual == offsets,
                f"{mode} lost or reordered {label} frames; missing RTP offsets {sorted(set(offsets) - set(actual))}, "
                f"expected {len(offsets)} frames, got {len(actual)}")
        for frame in pictures[mode]:
            received = receive_times[frame["pts"]]
            require(frame.get("receiveIsPacket") is True and received is not None and received > 0
                    and frame.get("receivedNs") == received,
                    f"{mode} {label} frame at RTP PTS {frame['pts']} lost its packet receive timestamp")
    require(all(rows == witnesses["software"] for rows in witnesses.values()),
            f"{label} changed or repeated a recorder tap")
    return pictures


def qualify_startup_crop(args, reordered):
    rate = 12
    step = RTP_CLOCK // rate
    count = 8 * rate
    coded = args.output / "coded.mp4"
    cropped = args.output / "crop-left32-top16.mp4"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"testsrc2=s=320x240:r={rate}", "-an",
             "-frames:v", str(count), "-c:v", "libx264", "-threads", "1", "-profile:v", "high", "-pix_fmt", "yuv420p",
             "-preset", "veryfast", "-tune", "zerolatency", "-bf", "2" if reordered else "0",
             "-g", str(rate), "-sc_threshold", "0",
             "-video_track_timescale", str(RTP_CLOCK), coded])
    command([args.ffmpeg, "-nostdin", "-v", "error", "-i", coded, "-map", "0:v:0", "-c", "copy", "-bsf:v",
             "h264_metadata=crop_left=32:crop_top=16", cropped])
    independent = independent_decode(args, cropped, clock=f"1/{RTP_CLOCK}")
    reference = independent["frames"]
    require([row["pts"] for row in reference] == list(range(0, count * step, step))
            and [i for i, row in enumerate(reference) if row["key_frame"]] == list(range(0, count, rate))
            and all(row["pix_fmt"] == "yuv420p" for row in reference)
            and any(row["pict_type"] == "B" for row in reference) == reordered,
            "The startup crop fixture must have exact RTP-clock ticks, one IDR per second, and matching frame reordering")
    write_json(args.output / "independent-source.json", independent)

    captured = probe_stream(args, cropped, "startup crop")
    software_packets, _ = captured["software"]
    vulkan_packets, vulkan_frames = captured["vulkan"]
    first_idr = next((row for row in vulkan_packets if row["idr"] and row["pts"] is not None), None)
    require(first_idr is not None, "The Vulkan subscriber did not tap a timestamped startup IDR")
    software_idr = next((row for row in software_packets if row["idr"] and row["pts"] is not None
                         and row["payloadHash"] == first_idr["payloadHash"]), None)
    require(software_idr is not None, "The software subscriber did not receive the Vulkan subscriber's startup IDR")
    require(vulkan_frames and vulkan_frames[0]["pts"] == first_idr["pts"],
            f"Vulkan startup lost the first IDR at PTS {first_idr['pts']}; "
            f"first output PTS was {vulkan_frames[0]['pts'] if vulkan_frames else None}")

    offsets = list(range(0, 2 * rate * step, step))
    pictures = verify_packet_window(captured, {"software": software_idr["pts"], "vulkan": first_idr["pts"]},
                                    offsets, [0, RTP_CLOCK], "startup crop")

    first_output = pictures["vulkan"][0]
    hardware = first_output["hardware"]
    fallback = hardware["backend"] == "software"
    if fallback:
        require(hardware["surfaceLimit"] == 0 and hardware["reason"].startswith("vulkan ")
                and "The hardware transfer cannot preserve the software decoder's frame crop." in hardware["reason"],
                f"The opening software frame must explain the Vulkan crop fallback: {hardware}")
    else:
        require(hardware["backend"] == "vulkan" and hardware["device"] and hardware["surfaceLimit"] == 32,
                f"The opening frame did not identify an active Vulkan decoder: {hardware}")
    maximum_delta = 0
    for software, attempted in zip(pictures["software"], pictures["vulkan"], strict=True):
        require(software["timeBase"] == attempted["timeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                and (software["width"], software["height"]) == (attempted["width"], attempted["height"])
                == (reference[0]["width"], reference[0]["height"])
                and software["hardware"]["backend"] == "software" and attempted["hardware"] == hardware,
                "The opening GOPs changed visible dimensions, clock or decoder provenance")
        maximum_delta = max(maximum_delta, color_delta(software["rgb"], attempted["rgb"]))
    require(maximum_delta <= (0 if fallback else 4), "Startup crop RGB differs from software decoding")
    return {"firstIdr": first_idr, "firstFrame": first_output, "startupFallback": fallback,
            "relativeRtpPts": offsets, "packetsCompared": len(offsets),
            "packetReceiveCorrelations": len(pictures["vulkan"]), "maximumRgbDelta": maximum_delta}


def boundary_frame(frames, name, tolerance=4, *, color=PALETTE["blue"]):
    candidates = [frame for frame in frames if color_delta(frame["rgb"], color) <= tolerance]
    require(len(candidates) == 1, f"{name} observed {len(candidates)} {color} boundary IDRs instead of one")
    return candidates[0]


def make_aspect_ratio_fixture(args, aspects=("4:3", "3:4")):
    count = 4 * RATE
    before, after = ("wide.mp4", "narrow.mp4")
    source_aspects = []
    for (name, color), sar in zip(((before, "red"), (after, "green")), aspects, strict=True):
        vf = f"setsar=sar={sar.replace(':', '/')}:max=65535,format=yuv420p"
        if name == after:
            vf += ",drawbox=color=blue:t=fill:enable='eq(n,0)'"
        segment = args.output / name
        command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i",
                 f"color=c={color}:s={SIZE[0]}x{SIZE[1]}:r={RATE}", "-vf", vf,
                 "-frames:v", str(count), "-an", "-c:v", "libx264", "-threads", "1",
                 "-profile:v", "high", "-tune", "zerolatency", "-bf", "0", "-g", str(RATE),
                 "-sc_threshold", "0", "-x264-params", "repeat-headers=1:open-gop=0",
                 "-video_track_timescale", str(RTP_CLOCK), segment])
        frames = independent_decode(args, segment, clock=str(Fraction(1, RTP_CLOCK)))["frames"]
        aspects = [frame["sample_aspect_ratio"] for frame in frames]
        require(aspects == [sar] * count, f"{name} does not have the expected source SAR and frame count")
        source_aspects.extend(aspects)
    concat = args.output / "join.ffconcat"
    concat.write_text(f"ffconcat version 1.0\nfile {before}\nduration 4\nfile {after}\n", encoding="ascii")
    source = args.output / "joined.mkv"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "concat", "-i", concat,
             "-map", "0:v:0", "-c:v", "copy", source])
    reference = independent_decode(args, source)
    require(len(reference["frames"]) == 2 * count, "The SAR fixture has an unexpected frame count")
    for i, (frame, sar) in enumerate(zip(reference["frames"], source_aspects, strict=True)):
        require((frame["width"], frame["height"]) == SIZE and frame["pix_fmt"] == "yuv420p"
                and frame["pts"] == i * (1000 // RATE) and bool(frame["key_frame"]) == (i % RATE == 0),
                f"The source SAR change also changed coded geometry, timing, or keyframes at frame {i}")
        # ffprobe reports the joined container's single display override. The
        # separately checked source segments specify the in-band SAR for RTSP.
        frame["sourceSampleAspectRatio"] = sar
    write_json(args.output / "independent-source.json", reference)
    return source, reference["frames"][count - RATE:count + 3 * RATE]


def qualify_aspect_ratio(args):
    aspects = ("1000:1001", "1001:1000") if args.ffv1_near_square else ("4:3", "3:4")
    source, reference = make_aspect_ratio_fixture(args, aspects)
    backends = ("software", "vulkan") if args.aspect_ratio == "vulkan" else ("software",)
    recorder = args.aspect_ratio if args.renderer else None
    captured = probe_stream(args, source, "SAR change", backends, recording_backend=recorder)
    anchors = {backend: boundary_frame(frames, backend)["pts"] for backend, (_, frames) in captured.items()}
    offsets = list(range(-RTP_CLOCK, 3 * RTP_CLOCK, RTP_CLOCK // RATE))
    pictures = verify_packet_window(captured, anchors, offsets, [-RTP_CLOCK, 0, RTP_CLOCK, 2 * RTP_CLOCK],
                                    "SAR change")
    result = {}
    for backend, frames in pictures.items():
        for offset, frame, expected in zip(offsets, frames, reference, strict=True):
            sar = Fraction(expected["sourceSampleAspectRatio"].replace(":", "/"))
            dar = float(sar * Fraction(expected["width"], expected["height"]))
            require(math.isclose(frame["displayAspectRatio"], dar, rel_tol=1e-12)
                    and frame["timeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                    and (frame["width"], frame["height"]) == SIZE and frame["rgbaBytes"] == SIZE[0] * SIZE[1] * 4
                    and color_delta(frame["rgb"], expected["rgb"]) <= 4,
                    f"{backend} changed aspect, coded pixels or PTS at RTP offset {offset}: {frame}")
            hardware = frame["hardware"]
            require(hardware["backend"] == backend and (backend != "vulkan" or
                    (hardware["device"] and hardware.get("vulkanDeviceUuid") and hardware["surfaceLimit"] == 32)),
                    f"{backend} did not use the requested decoder at RTP offset {offset}: {hardware}")
        result[backend] = {"framesCompared": len(frames), "first": frames[0], "changed": frames[RATE]}
    qualified = {"relativeRtpPts": offsets, "decoders": result}
    if recorder:
        qualified["archive"] = verify_aspect_recording(args, offsets, reference, pictures[recorder])
    return qualified


def make_midstream_crop(args, reordered):
    size = (320, 240)
    count = 4 * RATE
    before, after = (args.output / name for name in ("red.mp4", "green-coded.mp4"))
    for color, output in (("red", before), ("green", after)):
        filters = "format=yuv420p"
        if color == "green":
            filters += ",drawbox=color=blue:t=fill:enable='eq(n,0)'"
        command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"color=c={color}:s={size[0]}x{size[1]}:r={RATE}",
                 "-vf", filters, "-frames:v", str(count), "-an", "-c:v", "libx264", "-threads", "1",
                 "-pix_fmt", "yuv420p", "-profile:v", "high", "-level:v", "3.1", "-tune", "zerolatency",
                 "-preset", "veryfast", "-bf", "2" if reordered else "0", "-g", str(RATE), "-sc_threshold", "0",
                 "-x264-params", "repeat-headers=1:open-gop=0", "-video_track_timescale", str(RTP_CLOCK), output])
        info, = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
                                    "stream=profile,pix_fmt,coded_width,coded_height", "-of", "json", output]))["streams"]
        require(info["profile"] == "High" and info["pix_fmt"] == "yuv420p"
                and (info["coded_width"], info["coded_height"]) == size,
                f"{output.name} changed the H.264 profile or coded frame size")
    cropped = args.output / "green-cropped.mp4"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-i", after, "-map", "0:v:0", "-c", "copy", "-bsf:v",
             "h264_metadata=crop_left=32:crop_top=16", cropped])
    concat = args.output / "join.ffconcat"
    concat.write_text("ffconcat version 1.0\nfile red.mp4\nduration 4\nfile green-cropped.mp4\n", encoding="ascii")
    joined = args.output / "joined.mkv"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "concat", "-i", concat, "-map", "0:v:0", "-c", "copy", joined])
    independent = independent_decode(args, joined)
    frames = independent["frames"]
    require([row["pts"] for row in frames] == list(range(0, 2 * count * (1000 // RATE), 1000 // RATE))
            and [i for i, row in enumerate(frames) if row["key_frame"]] == list(range(0, 2 * count, RATE))
            and all(any(row["pict_type"] == "B" for row in segment) == reordered for segment in (frames[:count], frames[count:])),
            "Unexpected midstream crop timing, keyframes or frame reordering")
    for i, row in enumerate(frames):
        color = "red" if i < count else "blue" if i == count else "green"
        require(row["pix_fmt"] == "yuv420p" and row["width"] == size[0] and row["height"] == (240 if i < count else 224)
                and color_delta(row["rgb"], PALETTE[color]) <= 4, f"Unexpected cropped source frame {i}: {row}")
    write_json(args.output / "independent-source.json", independent)
    return joined, frames[count - RATE:count + 3 * RATE]


def qualify_midstream_crop(args, reordered):
    source, independent = make_midstream_crop(args, reordered)
    captured = probe_stream(args, source, "midstream crop")
    software_packets, software_frames = captured["software"]
    boundary = boundary_frame(software_frames, "Software midstream crop")
    software_idr = next((row for row in software_packets if row["idr"] and row["pts"] == boundary["pts"]), None)
    require(software_idr is not None, "Software did not tap the cropped blue IDR")
    vulkan_idr = next((row for row in captured["vulkan"][0] if row["idr"] and row["pts"] is not None
                       and row["payloadHash"] == software_idr["payloadHash"]), None)
    require(vulkan_idr is not None, "Vulkan did not tap the cropped blue IDR")
    offsets = list(range(-RTP_CLOCK, 3 * RTP_CLOCK, RTP_CLOCK // RATE))
    pictures = verify_packet_window(captured, {"software": software_idr["pts"], "vulkan": vulkan_idr["pts"]},
                                    offsets, [-RTP_CLOCK, 0, RTP_CLOCK, 2 * RTP_CLOCK], "midstream crop")

    before = pictures["vulkan"][RATE - 1]
    after = pictures["vulkan"][RATE]
    previous = before["hardware"]
    current = after["hardware"]
    adapter_uuid = previous.get("vulkanDeviceUuid") or ""
    require(previous["backend"] == "vulkan" and previous["device"] and previous["surfaceLimit"] == 32
            and len(adapter_uuid) == 36 and str(UUID(adapter_uuid)) == adapter_uuid and UUID(adapter_uuid).int != 0,
            f"The uncropped stream did not use an identified Vulkan decoder: {previous}")
    fallback = current["backend"] == "software"
    if fallback:
        require(current["surfaceLimit"] == 0 and current.get("vulkanDeviceUuid") == adapter_uuid
                and current["reason"].startswith("vulkan ")
                and "The hardware transfer cannot preserve the software decoder's frame crop." in current["reason"],
                f"The cropped IDR did not retain the Vulkan fallback cause and adapter: {current}")
    else:
        require(current == previous, f"The supported crop switched Vulkan adapter or backend: {current}")

    maximum_delta = 0
    for offset, software, attempted, reference in zip(offsets, pictures["software"], pictures["vulkan"], independent, strict=True):
        require(software["timeBase"] == attempted["timeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                and (software["width"], software["height"]) == (attempted["width"], attempted["height"])
                == (reference["width"], reference["height"]) and color_delta(software["rgb"], reference["rgb"]) <= 4
                and software["hardware"]["backend"] == "software"
                and attempted["hardware"] == (previous if offset < 0 else current),
                f"Midstream crop changed the visible frame, clock or decoder at RTP offset {offset}")
        delta = color_delta(software["rgb"], attempted["rgb"])
        require(delta <= (0 if fallback and offset >= 0 else 4),
                f"Midstream crop RGB differs from software decoding at RTP offset {offset}")
        maximum_delta = max(maximum_delta, delta)
    return {"source": str(source), "boundaryIdr": vulkan_idr, "beforeFrame": before, "boundaryFrame": after,
            "cropFallback": fallback, "relativeRtpPts": offsets, "packetsCompared": len(offsets),
            "packetReceiveCorrelations": len(pictures["vulkan"]), "maximumRgbDelta": maximum_delta}


def relative_window(rows, boundary, units_per_second):
    first = boundary - 2 * units_per_second
    last = boundary + (AFTER - 1) * (units_per_second // RATE)
    return [(row["pts"] - boundary, row) for row in rows if row["pts"] is not None and first <= row["pts"] <= last]


def start_recording(stack, args, url, *, backend="vulkan"):
    identity = dict(zip(("robotId", "cameraId"), RECORDER_ID, strict=True))
    write_json(args.output / "recording-feeds.json", {
        "version": 1, "feeds": [{**identity, "source": "rtsp", "url": url, "staleMs": 1500,
                                 "retryMs": 300, "openTimeoutMs": 3000, "readTimeoutMs": 2500}],
    })
    job = args.output / "recording-job.json"
    write_json(job, {
        "version": 1, "cameraConfig": "recording-feeds.json", "segmentMs": 20_000, "maxFramesPerSegment": 128,
        "tracks": [{**identity, "mode": "reencode", "encoding": args.record_encoding, "nominalDurationNs": 10**9 // RATE,
                    "clock": {"domain": "hostReceive", "sourceAnchorNs": 0, "sessionAnchorNs": 0,
                              "provenance": "fixture host receive"}}],
    })
    env = os.environ.copy()
    env.update(CONTAINER_VIDEO_DECODE=backend, CONTAINER_VIDEO_DECODE_DEVICE=str(args.device),
               CONTAINER_VIDEO_ENCODE=backend if args.record_encoding == "h264Mp4" else "software",
               CONTAINER_VIDEO_ENCODE_DEVICE=str(args.device))
    return start(stack, args.output, "recorder",
                 [args.renderer, "--record-camera-session", job, str(RECORDER_SECONDS), args.output / "archive"], env)


def sample_recording(args, archive, track, segment, frame, hardware, rgb, name, *, display_aspect=None):
    target = frame["sessionNs"]
    sample_command = [args.renderer, "--sample-camera-session", archive, str(target)]
    metadata = json.loads(command(sample_command))
    reported, = metadata["tracks"]
    require(metadata["sessionNs"] == target and reported["status"] == "available" and reported["frame"] == frame
            and reported["sourceDecodeHardware"] == hardware and "playbackDecodeHardware" not in reported,
            f"{name} returned the wrong source provenance or a decoder without reading video")
    png = args.output / f"archive-{name}.png"
    # Force software to distinguish playback from the archived Vulkan decoder.
    env = {**os.environ, "CONTAINER_VIDEO_DECODE": "software"}
    decoded = json.loads(command([*sample_command, *RECORDER_ID, png], env=env))
    sampled, = decoded["tracks"]
    require(decoded["sessionNs"] == target and sampled["status"] == "available" and sampled["frame"] == frame
            and sampled["media"] == f"{track['directory']}/{segment['media']}"
            and sampled["timeBase"] == segment["timeBase"]
            and sampled["sourceDecodeHardware"] == hardware and sampled["playbackDecodeHardware"]["backend"] == "software",
            f"{name} did not distinguish the original decoder from exact native playback")
    if display_aspect is not None:
        require("displayAspectRatio" not in reported and
                math.isclose(sampled.get("displayAspectRatio", 0), display_aspect, rel_tol=1e-12),
                f"{name} did not report the archive's decoded display aspect: {sampled}")
    pixels = command([args.ffmpeg, "-nostdin", "-v", "error", "-i", png, "-vf", "scale=2:2",
                      "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
    require(len(pixels) == 12 and color_delta(pixels[:3], rgb) <= 4,
            f"{name} sampled pixels do not match the independently decoded output PTS")
    write_json(args.output / f"archive-{name}.json", decoded)
    result = {"sessionNs": target, "outputPts": frame["outputPts"], "sourcePts": frame["sourcePts"],
              "sourceDecodeHardware": hardware, "playbackDecodeHardware": sampled["playbackDecodeHardware"]}
    if display_aspect is not None:
        result["displayAspectRatio"] = sampled["displayAspectRatio"]
    return result


def media_sar(record):
    text = record.get("sample_aspect_ratio")
    return Fraction(text.replace(":", "/")) if text and text != "N/A" else Fraction(1)


def verify_aspect_recording(args, offsets, reference, live_frames):
    archive = args.output / "archive"
    index = json.loads(command([args.renderer, "--inspect-camera-session", archive]))
    write_json(args.output / "archive-inspect.json", index)
    track, = index["tracks"]
    require(index["state"] == "complete" and not index["incompleteTail"] and track["mode"] == "reencode"
            and (track["robotId"], track["cameraId"]) == RECORDER_ID,
            "Expected a complete recorder archive for the SAR change")
    source_hardware = live_frames[0]["hardware"]
    require(all(frame["hardware"] == source_hardware for frame in live_frames),
            "The SAR-only input unexpectedly switched decoder")
    codec = "h264" if args.record_encoding == "h264Mp4" else "ffv1"
    encoder = args.aspect_ratio if codec == "h264" else "software"
    observed, streams = [], {}

    for segment in track["segments"]:
        ordinal = segment["ordinal"]
        media = archive / track["directory"] / segment["media"]
        base = Fraction(segment["timeBase"]["numerator"], segment["timeBase"]["denominator"])
        decoded = independent_decode(args, media, clock=str(base), codec=codec)
        stream_info = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
                                         "stream=width,height,sample_aspect_ratio,display_aspect_ratio", "-of", "json", media]))
        stream, = stream_info["streams"]
        streams[ordinal] = {"stream": stream, "media": str(media), "closure": segment["closure"],
                            "sampleAspectRatio": segment.get("sampleAspectRatio"),
                            "encodeHardware": segment["encodeHardware"], "frameCount": segment["frameCount"]}
        decoded["geometry"] = stream
        write_json(args.output / f"independent-archive-{ordinal}.json", decoded)
        require(len(decoded["frames"]) == len(segment["frames"]) == segment["frameCount"]
                and decoded["frames"][0]["key_frame"] == 1 and decoded["frames"][0]["pts"] == 0
                and (stream["width"], stream["height"]) == SIZE,
                f"SAR segment {ordinal} must start at zero on an independently decodable keyframe: {streams[ordinal]}")
        hardware = segment["encodeHardware"]
        require(hardware["backend"] == encoder and (encoder != "vulkan" or
                hardware.get("vulkanDeviceUuid") == source_hardware["vulkanDeviceUuid"]),
                f"Segment {ordinal} used an unexpected encoder: {hardware}")
        require(segment["sourceDecodeSpans"] == [{"firstFrameId": segment["frames"][0]["frameId"], "hardware": source_hardware}],
                f"Segment {ordinal} did not retain the active source decoder")
        for indexed, actual in zip(segment["frames"], decoded["frames"], strict=True):
            duration = actual.get("duration", actual.get("pkt_duration"))
            require(actual["pts"] == indexed["outputPts"] and duration == indexed["outputDurationPts"]
                    and (actual["width"], actual["height"]) == SIZE,
                    f"The independent frame does not match the indexed geometry, PTS and duration: {indexed}, {actual}")
            if indexed["sourcePts"] is not None:
                observed.append((segment, indexed, actual, base))

    # Match the blue IDR, since each subscriber can have a different RTP epoch.
    boundary = boundary_frame([row[2] for row in observed], "SAR archive", ARCHIVE_RGB_TOLERANCE)
    origin = next(row[1]["sourcePts"] for row in observed if row[2] is boundary)
    measured = [(row[1]["sourcePts"] - origin, row) for row in observed
                if offsets[0] <= row[1]["sourcePts"] - origin <= offsets[-1]]
    require([offset for offset, _ in measured] == offsets,
            "The recording lost, repeated, or reordered frames across the aspect change")
    window = dict(measured)
    before = window[-RTP_CLOCK // RATE]
    after = window[0]
    require(before[0]["closure"] == "formatChange" and after[0]["ordinal"] == before[0]["ordinal"] + 1
            and before[0]["frames"][-1] == before[1] and after[0]["frames"][0] == after[1]
            and before[1]["sessionEndNs"] is not None and before[1]["sessionEndNs"] == after[1]["sessionNs"],
            f"Expected a gap-free segment boundary at the blue frame: {streams}")

    for offset, expected, live_frame in zip(offsets, reference, live_frames, strict=True):
        segment, indexed, actual, base = window[offset]
        sar_text = expected["sourceSampleAspectRatio"]
        sar = Fraction(sar_text.replace(":", "/"))
        dar = Fraction(*SIZE) * sar
        stored = segment.get("sampleAspectRatio")
        stream = streams[segment["ordinal"]]["stream"]
        require(isinstance(stored, dict) and type(stored.get("numerator")) is int and type(stored.get("denominator")) is int
                and stored == {"numerator": sar.numerator, "denominator": sar.denominator},
                f"Archived exact aspect is missing or changed at RTP offset {offset}: {stream}, {stored}")
        if args.ffv1_near_square:
            # Some Matroska muxers omit this small difference in their display dimensions.
            require(media_sar(stream) == media_sar(actual) and media_sar(stream) in (Fraction(1), sar),
                    f"The FFV1 media declares an unexpected aspect at RTP offset {offset}: {stream}, {actual}")
        else:
            require(stream.get("sample_aspect_ratio") == actual.get("sample_aspect_ratio") == sar_text
                    and stream.get("display_aspect_ratio") == f"{dar.numerator}:{dar.denominator}",
                    f"Archived sample or display aspect changed at RTP offset {offset}: {stream}, {stored}, {actual}")
        require(indexed["sourceTimeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                and base * indexed["outputDurationPts"] == Fraction(1, RATE)
                and base * (indexed["outputPts"] - segment["frames"][0]["outputPts"]) ==
                Fraction(indexed["sourcePts"] - segment["frames"][0]["sourcePts"], RTP_CLOCK)
                and color_delta(actual["rgb"], live_frame["rgb"]) <= ARCHIVE_RGB_TOLERANCE,
                f"Recorded colors or timing differ from the live input at RTP offset {offset}: {indexed}, {actual}")

    samples = {}
    for label, (segment, frame, actual, _) in (("wide", before), ("narrow", after)):
        sar = segment["sampleAspectRatio"]
        receipt_dar = float(Fraction(*SIZE) * Fraction(sar["numerator"], sar["denominator"]))
        sample = sample_recording(args, archive, track, segment, frame, source_hardware, actual["rgb"], label,
                                  display_aspect=receipt_dar)
        media = archive / track["directory"] / segment["media"]
        native = json.loads(command([args.media_probe, "-", "--seek-pts", str(frame["outputPts"]), media],
                                   env={**os.environ, "CONTAINER_VIDEO_DECODE": "software"}))["tracks"][0]["seek"]
        file_dar = float(Fraction(*SIZE) * media_sar(actual))
        require(native["pts"] == frame["outputPts"] and (native["width"], native["height"]) == SIZE
                and math.isclose(native["displayAspectRatio"], file_dar, rel_tol=1e-12)
                and color_delta(native["rgb"][0], actual["rgb"]) <= ARCHIVE_RGB_TOLERANCE,
                f"The native media reader did not seek to the expected aspect, coded dimensions and pixels: {native}")
        samples[label] = {**sample, "nativeFrame": native}
    return {"index": str(args.output / "archive-inspect.json"), "segments": list(streams.values()),
            "framesCompared": len(window), "sourceDecodeHardware": source_hardware, "samples": samples}


def verify_recording(args, captured, live_window, reordered):
    archive = args.output / "archive"
    index = json.loads(command([args.renderer, "--inspect-camera-session", archive]))
    write_json(args.output / "archive-inspect.json", index)
    track, = index["tracks"]
    require(index["state"] == "complete" and not index["incompleteTail"]
            and (track["robotId"], track["cameraId"]) == RECORDER_ID and track["mode"] == "reencode",
            "The recorder did not publish a complete independent RTSP archive")
    matching = [segment for segment in track["segments"] if len(segment.get("sourceDecodeSpans", [])) == 2]
    require(len(matching) == 1, "Expected one segment with a Vulkan-to-software source decode transition")
    segment, = matching
    before, after = segment["sourceDecodeSpans"]
    hardware, fallback = before["hardware"], after["hardware"]
    frames = segment["frames"]
    require(before["firstFrameId"] == frames[0]["frameId"]
            and hardware["backend"] == "vulkan" and hardware["surfaceLimit"] == 32
            and fallback["backend"] == "software" and fallback["surfaceLimit"] == 0
            and "progressive 8-bit 4:2:0 H.264" in fallback["reason"]
            and track["recordingStatus"]["sourceDecodeHardware"] == fallback,
            "The archive did not retain both decoder states and the last committed fallback reason")
    codec, encoder = ("h264", "vulkan") if args.record_encoding == "h264Mp4" else ("ffv1", "software")
    require(segment["codec"] == codec and segment["encodeHardware"]["backend"] == encoder
            and (encoder != "vulkan" or segment["encodeHardware"]["vulkanDeviceUuid"] == hardware["vulkanDeviceUuid"]),
            f"The archive did not use the requested {encoder} {codec} encoder on the selected adapter")
    base = Fraction(segment["timeBase"]["numerator"], segment["timeBase"]["denominator"])
    media = archive / track["directory"] / segment["media"]
    decoded = independent_decode(args, media, clock=str(base), codec=codec)
    write_json(args.output / "independent-archive.json", decoded)
    require(decoded["frames"][0]["key_frame"] == 1
            and len(decoded["frames"]) == len(frames) == segment["frameCount"],
            "The archive segment is not a self-contained indexed video")
    boundary = boundary_frame(decoded["frames"], "Archived video", ARCHIVE_RGB_TOLERANCE)
    boundary_index = decoded["frames"].index(boundary)
    boundary_frame_id = frames[boundary_index]["frameId"]
    require(after["firstFrameId"] == boundary_frame_id, "The software decoder span did not start at the stored blue IDR")
    boundary_source = frames[boundary_index]["sourcePts"]
    require(boundary_source is not None, "The archived profile-switch frame is missing its source PTS")
    first_offset, last_offset = min(live_window), max(live_window)
    window = []
    for frame, actual in zip(frames, decoded["frames"], strict=True):
        require(actual["pts"] == frame["outputPts"] and (actual["width"], actual["height"]) == SIZE,
                f"The stored video does not match the frame index: {frame}")
        if frame["sourcePts"] is not None:
            offset = frame["sourcePts"] - boundary_source
            if first_offset <= offset <= last_offset:
                window.append((offset, frame, actual))
    require([offset for offset, _, _ in window] == list(live_window),
            "The recorder lost, duplicated, or reordered frames across the Vulkan-to-software handoff")
    for (offset, frame, actual), (_, reference) in zip(window, captured, strict=True):
        from_span = hardware if frame["frameId"] < boundary_frame_id else fallback
        require(frame["sourceTimeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                and (frame["outputPts"] - boundary["pts"]) * base == Fraction(offset, RTP_CLOCK)
                and color_delta(actual["rgb"], reference["rgb"]) <= ARCHIVE_RGB_TOLERANCE
                and from_span == live_window[offset]["hardware"],
                f"Recorded provenance, pixels or PTS differ at RTP offset {offset}: {frame}")

    samples = {}
    # Reordered RTP may arrive out of presentation order, leaving some rows
    # unmapped in the host receive clock. Their media PTS are asserted above.
    for name, items, source in (
        ("vulkan", reversed([row for row in window if row[0] < 0]), hardware),
        ("software", (row for row in window if row[0] >= 0), fallback),
    ):
        mapped = next((row for row in items if row[1]["sessionNs"] is not None), None)
        require(mapped is not None, f"The archive has no mapped sample for the {name} decoder span")
        offset, frame, actual = mapped
        if not reordered and name == "software":
            require(offset == 0, "The in-order profile-switch IDR must be available for exact session sample")
        samples[name] = sample_recording(args, archive, track, segment, frame, source, actual["rgb"], name)
    return {"index": str(args.output / "archive-inspect.json"), "segmentOrdinal": segment["ordinal"],
            "framesCompared": len(window), "sourceDecodeSpans": segment["sourceDecodeSpans"],
            "encodeHardware": segment["encodeHardware"], "samples": samples}


def capture_profile_recovery(args, source):
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        front_url, rear_url = (f"rtsp://127.0.0.1:{port}/{path}" for path in ("front", "rear"))
        publisher = start(stack, args.output, "publish-front", [args.ffmpeg, "-nostdin", "-v", "warning", "-re", "-i", source,
                          "-map", "0:v:0", "-c:v", "copy", "-rtsp_transport", "tcp", "-f", "rtsp", front_url])
        rear = publish(stack, args, "publish-rear", rear_url, SIZE, RATE, "yellow")
        wait_publishers(args, publisher, rear)
        recorder = start_recording(stack, args, front_url) if args.renderer else None
        probes = {mode: start_probe(stack, args, mode, front_url, mode) for mode in ("software", "vulkan")}
        healthy = start_probe(stack, args, "healthy-rear", rear_url, "vulkan")
        for label, probe in {"front publisher": publisher, **probes}.items():
            require(probe.wait(timeout=20) == 0, f"Profile recovery {label} failed; see its log")
        if recorder is not None:
            require(recorder.wait(timeout=5) == 0, "Profile recovery recorder failed; see recorder.log")
        require(healthy.poll() is None and rear.poll() is None, "Rear camera stopped during profile changes")
        stop_owned(healthy)
        stop_owned(rear)
    return {mode: read_probe(args.output / f"{mode}.log") for mode in (*probes, "healthy-rear")}


def verify_profile_recovery_recording(args, offsets, live_frames, *, startup=False):
    archive = args.output / "archive"
    index = json.loads(command([args.renderer, "--inspect-camera-session", archive]))
    write_json(args.output / "archive-inspect.json", index)
    track, = index["tracks"]
    require(index["state"] == "complete" and not index["incompleteTail"] and track["mode"] == "reencode"
            and (track["robotId"], track["cameraId"]) == RECORDER_ID,
            "Expected a complete recorder archive for the RTSP profile recovery")
    transitions = [(0, "restored", RECOVERY_IDR_COLOR)] if startup else [
        (0, "fallback", PALETTE["blue"]), (PROFILE_SECONDS * RTP_CLOCK, "restored", RECOVERY_IDR_COLOR)]
    matching = [segment for segment in track["segments"] if len(segment.get("sourceDecodeSpans", [])) == 1 + len(transitions)]
    require(len(matching) == 1, "Expected one same-extent segment with every source decoder state")
    segment, = matching
    frames = segment["frames"]
    codec, encoder = ("h264", "vulkan") if args.record_encoding == "h264Mp4" else ("ffv1", "software")
    hardware = segment["encodeHardware"]
    require(segment["codec"] == codec and hardware["backend"] == encoder and (encoder != "vulkan" or
            hardware.get("vulkanDeviceUuid") == live_frames[0]["hardware"]["vulkanDeviceUuid"]),
            f"The archive did not use the requested {encoder} {codec} encoder: {hardware}")
    base = Fraction(segment["timeBase"]["numerator"], segment["timeBase"]["denominator"])
    media = archive / track["directory"] / segment["media"]
    decoded = independent_decode(args, media, clock=str(base), codec=codec)
    write_json(args.output / "independent-archive.json", decoded)
    require(len(decoded["frames"]) == len(frames) == segment["frameCount"]
            and decoded["frames"][0]["key_frame"] == 1 and decoded["frames"][0]["pts"] == 0,
            "The segment is missing independently decodable output frames")
    boundaries = [boundary_frame(decoded["frames"], "Profile recovery archive", ARCHIVE_RGB_TOLERANCE, color=color)
                  for _, _, color in transitions]
    spans = segment["sourceDecodeSpans"]
    expected_spans = [(frames[0]["frameId"], live_frames[0]["hardware"])]
    for (offset, _, _), boundary in zip(transitions, boundaries, strict=True):
        frame_id = frames[decoded["frames"].index(boundary)]["frameId"]
        expected_spans.append((frame_id, live_frames[offsets.index(offset)]["hardware"]))
    require([(span["firstFrameId"], span["hardware"]) for span in spans] == expected_spans,
            f"The archive source spans did not advance at the profile transition IDRs: {spans}")
    require(track["recordingStatus"]["sourceDecodeHardware"] == spans[-1]["hardware"], "The archive status lost recovery")
    start = frames[decoded["frames"].index(boundaries[0])]["sourcePts"]
    require(start is not None, "Missing source clock at the first archived transition IDR")
    window = []
    for frame, actual in zip(frames, decoded["frames"], strict=True):
        require(actual["pts"] == frame["outputPts"] and (actual["width"], actual["height"]) == SIZE,
                f"The independently decoded archive differs from its index: {frame}")
        if frame["sourcePts"] is not None and offsets[0] <= frame["sourcePts"] - start <= offsets[-1]:
            window.append((frame["sourcePts"] - start, frame, actual))
    require([offset for offset, _, _ in window] == offsets,
            "Archived source timestamps lost, duplicated, or reordered frames across profile changes")
    for (offset, indexed, actual), live_frame in zip(window, live_frames, strict=True):
        require(indexed["sourceTimeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
                and (actual["pts"] - boundaries[0]["pts"]) * base == Fraction(offset, RTP_CLOCK)
                and base * indexed["outputDurationPts"] == Fraction(1, RATE)
                and color_delta(actual["rgb"], live_frame["rgb"]) <= ARCHIVE_RGB_TOLERANCE,
                f"Archived timing or pixels changed at RTP offset {offset}: {indexed}, {actual}")

    result = {}
    phases = [("initial", reversed([row for row in window if row[0] < 0]))]
    starts = [offset for offset, _, _ in transitions] + [offsets[-1] + 1]
    for (offset, name, _), end in zip(transitions, starts[1:], strict=True):
        phases.append((name, [row for row in window if offset <= row[0] < end]))
    for (name, rows), span in zip(phases, spans, strict=True):
        mapped = next((row for row in rows if row[1]["sessionNs"] is not None), None)
        require(mapped is not None, f"No mapped session sample for the {name} decoder interval")
        offset, frame, actual = mapped
        result[name] = sample_recording(args, archive, track, segment, frame, span["hardware"], actual["rgb"], name)
        result[name]["relativeRtpPts"] = offset
    return {"index": str(args.output / "archive-inspect.json"), "segmentOrdinal": segment["ordinal"],
            "framesCompared": len(window), "sourceDecodeSpans": spans, "encodeHardware": hardware, "samples": result}


def qualify_profile_recovery(args, *, level_only=False):
    capability = capture_h264_level_capability(args) if level_only else None
    source, reference = make_profile_recovery_fixture(args, level_only=level_only)
    captured = capture_profile_recovery(args, source)
    _, rear = captured.pop("healthy-rear")
    switch = PROFILE_SECONDS * RTP_CLOCK
    step = RTP_CLOCK // RATE
    anchors = {}
    for backend, (packets, frames) in captured.items():
        start = boundary_frame(frames, backend)["pts"]
        restored = boundary_frame(frames, backend, color=RECOVERY_IDR_COLOR)["pts"]
        require(start is not None and restored is not None and restored - start == switch,
                f"{backend} did not preserve the position of both IDRs")
        anchors[backend] = start
        for boundary in (0, switch):
            previous = [row["pts"] - start for row in packets if row["pts"] is not None
                        and boundary - RTP_CLOCK <= row["pts"] - start < boundary]
            require(any(after < before for before, after in zip(previous, previous[1:])),
                    f"{backend} was not exercising reordered H.264 before switch {boundary}")
    offsets = list(range(-RTP_CLOCK, 2 * switch - RTP_CLOCK, step))
    idrs = list(range(offsets[0], offsets[-1], RTP_CLOCK))
    pictures = verify_packet_window(captured, anchors, offsets, idrs, "profile recovery")
    initial = pictures["vulkan"][0]["hardware"]
    fallback = pictures["vulkan"][RATE]["hardware"]
    recovered = pictures["vulkan"][(PROFILE_SECONDS + 1) * RATE]["hardware"]
    fallback_reason = (f"H.264 decode level 6.0 exceeds the Vulkan profile's maximum level {capability['maximumH264Level'] / 10:.1f}." if level_only
                       else "progressive 8-bit 4:2:0 H.264")
    require(initial["backend"] == "vulkan" and initial["surfaceLimit"] == 32 and initial.get("vulkanDeviceUuid")
            and fallback["backend"] == "software" and fallback["surfaceLimit"] == 0
            and fallback.get("vulkanDeviceUuid") == initial["vulkanDeviceUuid"]
            and fallback_reason in fallback["reason"],
            f"Expected an attributed Vulkan-to-software transition: {initial}, {fallback}")
    if capability:
        require(initial["vulkanDeviceUuid"] == capability["device"]["deviceUUID"],
                "RTSP level recovery selected a different Vulkan adapter from its capability inventory")
    require(recovered["backend"] == "vulkan" and recovered["surfaceLimit"] == 32
            and recovered.get("vulkanDeviceUuid") == initial["vulkanDeviceUuid"],
            f"The returning 4:2:0 IDR did not resume the original Vulkan decoder: {recovered}")
    for mode, frames in pictures.items():
        for offset, frame in zip(offsets, frames, strict=True):
            expected = reference[PROFILE_SECONDS * RATE + offset // step]
            verify_profile_picture(frame, expected, f"{mode} RTP offset {offset}")
            hardware = frame["hardware"]
            if mode == "software":
                require(hardware["backend"] == "software" and hardware["surfaceLimit"] == 0,
                        f"Software control changed decoder at RTP offset {offset}: {hardware}")
            else:
                expected_hardware = initial if offset < 0 else fallback if offset < switch else recovered
                require(hardware == expected_hardware, f"Incorrect decoder at RTP offset {offset}: {hardware}")
    rear = [frame for frame in rear if frame["pts"] is not None]
    require(len(rear) >= (2 * PROFILE_SECONDS + 1) * RATE
            and all(b["pts"] - a["pts"] == step for a, b in zip(rear, rear[1:]))
            and all(row["hardware"] == rear[0]["hardware"] and row["hardware"]["backend"] == "vulkan"
                    and color_delta(row["rgb"], PALETTE["yellow"]) <= 4 for row in rear),
            "The independent rear camera changed decoder or lost frames during RTSP recovery")
    if capability:
        require(rear[0]["hardware"].get("vulkanDeviceUuid") == capability["device"]["deviceUUID"],
                "The healthy rear stream selected a different Vulkan adapter during level recovery")
    result = {"relativeRtpPts": offsets, "fallbackOffset": 0, "recoveryOffset": switch, "rearFrames": len(rear),
              "hardware": {"initial": initial, "fallback": fallback, "restored": recovered}}
    if capability:
        result["levelCapability"] = capability
        result["sourceParameterSets"] = json.loads((args.output / "independent-source.json").read_bytes())["parameterSets"]
    if args.renderer:
        result["archive"] = verify_profile_recovery_recording(args, offsets, pictures["vulkan"])
    return result


def verify_profile_picture(frame, reference, label):
    require(frame["timeBase"] == {"numerator": 1, "denominator": RTP_CLOCK}
            and (frame["width"], frame["height"]) == SIZE and frame["rgbaBytes"] == SIZE[0] * SIZE[1] * 4
            and math.isclose(frame["displayAspectRatio"], SIZE[0] / SIZE[1], rel_tol=1e-12)
            and color_delta(frame["rgb"], reference["rgb"]) <= 4,
            f"{label} changed timing, pixels or geometry: {frame}")


def verify_supported_startup(args, profile, expected_uuid):
    source = args.output / f"{profile}.mp4"
    parameters = write_profile_clip(args, source, "red", profile, "yuv420p")
    reference = independent_decode(args, source, clock="1/90000")["frames"]
    hardware_modes = {"software": 0, "vulkan": 32}
    captured = probe_stream(args, source, profile)
    # RTP may omit a subscriber's first timestamp. Use the same timestamped IDR on both readers.
    idrs = {mode: {packet["payloadHash"]: packet["pts"] for packet in packets if packet["idr"] and packet["pts"] is not None}
            for mode, (packets, _) in captured.items()}
    common = next((digest for digest in idrs["software"] if digest in idrs["vulkan"]), None)
    require(common is not None, f"The {profile} controls did not receive a common timestamped IDR")
    anchors = {mode: positions[common] for mode, positions in idrs.items()}
    offsets = list(range(0, RTP_CLOCK, RTP_CLOCK // RATE))
    pictures = verify_packet_window(captured, anchors, offsets, [0], f"{profile} startup")
    result = {"source": parameters, "framesCompared": len(offsets)}
    for mode, frames in pictures.items():
        opening = captured[mode][1][0]
        hardware = opening["hardware"]
        require(hardware["backend"] == mode and hardware["surfaceLimit"] == hardware_modes[mode]
                and (mode != "vulkan" or hardware.get("vulkanDeviceUuid") == expected_uuid),
                f"The first {profile} frame did not use {mode}: {opening}")
        verify_profile_picture(opening, reference[0], f"{mode} first {profile} frame")
        for frame, expected in zip(frames, reference[:len(offsets)], strict=True):
            verify_profile_picture(frame, expected, f"{mode} {profile} startup")
            require(frame["hardware"] == hardware, f"{mode} changed hardware during {profile} startup")
        result[mode] = hardware
    return result


def qualify_startup_profile_recovery(args):
    output = args.output
    args.output = output / "unsupported-start"
    args.output.mkdir()
    source, reference = make_profile_recovery_fixture(args, startup=True)
    captured = probe_stream(args, source, "unsupported startup", ("software", "vulkan", "cuda", "auto"),
                            recording_backend="vulkan" if args.renderer else None, no_video_icd=args.no_video_icd)
    relay_log = (args.output / "mediamtx.log").read_text(encoding="utf-8", errors="replace")
    readers = [line for line in relay_log.splitlines() if "is reading from path 'front'" in line]
    require(len(readers) == len(captured) + int(bool(args.renderer)),
            f"Expected one MediaMTX read session per probe and recorder: {readers}")
    require(relay_log.count("is publishing to path 'front'") == 1, "Expected one continuous H.264 publication")
    anchors = {mode: boundary_frame(frames, mode, color=RECOVERY_IDR_COLOR)["pts"]
               for mode, (_, frames) in captured.items()}
    step = RTP_CLOCK // RATE
    offsets = list(range(-RTP_CLOCK, 3 * RTP_CLOCK, step))
    pictures = verify_packet_window(captured, anchors, offsets, [-RTP_CLOCK, 0, RTP_CLOCK, 2 * RTP_CLOCK],
                                    "startup profile recovery")
    for mode, frames in pictures.items():
        packets, all_frames = captured[mode]
        before = [row["pts"] - anchors[mode] for row in packets if row["pts"] is not None
                  and -RTP_CLOCK <= row["pts"] - anchors[mode] < 0]
        require(any(after < previous for previous, after in zip(before, before[1:])),
                f"{mode} did not see a reordered H.264 GOP before the compatible IDR")
        verify_profile_picture(all_frames[0], reference[0], f"{mode} opening 4:4:4 frame")
        for offset, frame in zip(offsets, frames, strict=True):
            verify_profile_picture(frame, reference[PROFILE_SECONDS * RATE + offset // step], f"{mode} RTP offset {offset}")

    opening = captured["vulkan"][1][0]["hardware"]
    recovered = pictures["vulkan"][RATE]["hardware"]
    device_uuid = opening.get("vulkanDeviceUuid")
    require(device_uuid and UUID(device_uuid).int and opening["backend"] == "software" and opening["surfaceLimit"] == 0
            and "progressive 8-bit 4:2:0 H.264" in opening["reason"],
            f"Vulkan did not open the unsupported 4:4:4 startup in software: {opening}")
    require(recovered["backend"] == "vulkan" and recovered["surfaceLimit"] == 32
            and recovered.get("vulkanDeviceUuid") == device_uuid,
            f"The startup-rejected Vulkan decoder did not recover on the compatible IDR: {recovered}")
    expected = {"software": ("software", "software"), "vulkan": ("software", "vulkan")}
    cuda_opening = captured["cuda"][1][0]["hardware"]["backend"]
    require(cuda_opening in ("software", "cuda"), f"Unexpected explicit CUDA control backend: {cuda_opening}")
    expected["auto"] = ("cuda", "cuda") if cuda_opening == "cuda" else ("software", "vulkan")
    if cuda_opening == "software":
        auto_opening = captured["auto"][1][0]["hardware"]
        require("progressive 8-bit 4:2:0 H.264" in auto_opening["reason"] and "cuda" in auto_opening["reason"].lower(),
                f"Automatic mode did not try both hardware backends at startup: {auto_opening}")
    if args.no_video_icd:
        expected["no-video"] = ("software", "software")
        no_video = captured["no-video"][1][0]["hardware"]
        require(no_video.get("vulkanDeviceUuid") and no_video["vulkanDeviceUuid"] != device_uuid
                and "Missing Vulkan device extension VK_KHR_video_queue" in no_video["reason"],
                f"The optional no-video ICD did not prove that the selected adapter lacks Vulkan video: {no_video}")

    result = {"framesCompared": len(offsets), "relativeRtpPts": offsets, "readerSessions": len(readers), "hardware": {}}
    for mode, frames in pictures.items():
        first = captured[mode][1][0]["hardware"]
        compatible = frames[RATE]["hardware"]
        if mode in expected:
            require((first["backend"], compatible["backend"]) == expected[mode],
                    f"{mode} used incorrect backends at startup and the compatible IDR: {first}, {compatible}")
        else:
            require(compatible["backend"] in ("software", "cuda"),
                    f"Explicit CUDA unexpectedly changed to {compatible} on the compatible IDR")
        for offset, frame in zip(offsets, frames, strict=True):
            hardware = first if offset < 0 else compatible
            require(frame["hardware"] == hardware and hardware["surfaceLimit"] == (0 if hardware["backend"] == "software" else 32)
                    and (hardware["backend"] != "vulkan" or hardware.get("vulkanDeviceUuid") == device_uuid),
                    f"{mode} used incorrect hardware at RTP offset {offset}: {frame}")
        result["hardware"][mode] = {"initial": first, "restored": compatible}
    if args.renderer:
        result["archive"] = verify_profile_recovery_recording(args, offsets, pictures["vulkan"], startup=True)
    for profile in ("baseline", "high"):
        args.output = output / profile
        args.output.mkdir()
        result[profile] = verify_supported_startup(args, profile, device_uuid)
    return result


def qualify(args, source, reference, reordered):
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        front_url, rear_url = (f"rtsp://127.0.0.1:{port}/{path}" for path in ("front", "rear"))
        front = start(stack, args.output, "publish-front", [args.ffmpeg, "-nostdin", "-v", "warning", "-re", "-i", source,
                      "-map", "0:v:0", "-c:v", "copy", "-rtsp_transport", "tcp", "-f", "rtsp", front_url])
        rear = publish(stack, args, "publish-rear", rear_url, SIZE, RATE, "yellow")
        wait_publishers(args, front, rear)
        recorder = start_recording(stack, args, front_url) if args.renderer else None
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
        if recorder is not None:
            require(recorder.wait(timeout=5) == 0, f"Native recording failed; see {args.output / 'recorder.log'}")
        require(healthy.poll() is None and rear.poll() is None, "The healthy stream stopped during front fallback")
        stop_owned(healthy)

    relay_log = (args.output / "mediamtx.log").read_text(encoding="utf-8", errors="replace")
    require(relay_log.count("is publishing to path 'front'") == 1
            and relay_log.count("is reading from path 'front'") == (4 if recorder is not None else 3),
            "The front publisher or one of its readers opened another session")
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
    vulkan_window = {}
    for backend in probes:
        packets, frames = captures[backend]
        boundary = boundary_frame(frames, backend)
        frame_window = relative_window(frames, boundary["pts"], RTP_CLOCK)
        if backend == "vulkan":
            vulkan_window = dict(frame_window)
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
    result = {"front": matches, "rearFrames": len(rear_frames), "relativeRtpPts": expected_rtp}
    if recorder is not None:
        result["archive"] = verify_recording(args, captured, vulkan_window, reordered)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("media-probe", "mediamtx", "ffmpeg", "ffprobe", "output"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--device", type=int, default=0, help="Vulkan device ordinal")
    parser.add_argument("--include-in-order", action="store_true", help="Also verify a no-B-frame predecessor")
    lane = parser.add_mutually_exclusive_group()
    lane.add_argument("--aspect-ratio", choices=("software", "vulkan"),
                      help="Run only the midstream aspect change with software or with both decoders")
    lane.add_argument("--profile-recovery", action="store_true", help="Recover Vulkan on the next compatible in-band H.264 profile")
    lane.add_argument("--level-recovery", action="store_true",
                      help="Verify level-only High 4.0 to 6.0 to 4.0 fallback when the reported maximum is below 6.0")
    lane.add_argument("--startup-profile-recovery", action="store_true",
                      help="Recover Vulkan from a startup H.264 profile rejection on the first compatible IDR")
    parser.add_argument("--no-video-icd", type=Path, help="Also exercise a Vulkan ICD without video for startup recovery")
    parser.add_argument("--vulkaninfo", type=Path, help="VulkanInfo with --show-video-props (required for --level-recovery)")
    parser.add_argument("--renderer", type=Path, help="Also record and sample the stream with the production camera recorder")
    parser.add_argument("--record-encoding", choices=("h264Mp4", "ffv1Matroska"), default="h264Mp4",
                        help="Record H.264 MP4 with the tested backend or use software FFV1")
    parser.add_argument("--ffv1-near-square", action="store_true", help="Test exact FFV1 archive aspect near square pixels")
    args = parser.parse_args()
    if args.level_recovery and args.vulkaninfo is None:
        parser.error("--level-recovery requires --vulkaninfo for independent level support evidence")
    if args.vulkaninfo is not None:
        args.vulkaninfo = args.vulkaninfo.resolve(strict=True)
    if args.ffv1_near_square and not (args.aspect_ratio and args.renderer and args.record_encoding == "ffv1Matroska"):
        parser.error("--ffv1-near-square requires --aspect-ratio, --renderer and --record-encoding ffv1Matroska")
    if args.no_video_icd is not None:
        if not args.startup_profile_recovery:
            parser.error("--no-video-icd requires --startup-profile-recovery")
        args.no_video_icd = args.no_video_icd.resolve(strict=True)
    for flag in ("media_probe", "mediamtx", "ffmpeg", "ffprobe"):
        setattr(args, flag, getattr(args, flag).resolve(strict=True))
    if args.renderer:
        args.renderer = args.renderer.resolve(strict=True)
    require(args.device >= 0, "The Vulkan device ordinal must be nonnegative")
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    if args.aspect_ratio:
        args.output = output
        write_json(output / "results.json", qualify_aspect_ratio(args))
        print(output / "results.json")
        return
    if args.profile_recovery or args.startup_profile_recovery or args.level_recovery:
        args.output = output
        if args.level_recovery:
            result = qualify_profile_recovery(args, level_only=True)
        else:
            qualify_profile = qualify_startup_profile_recovery if args.startup_profile_recovery else qualify_profile_recovery
            result = qualify_profile(args)
        write_json(output / "results.json", result)
        print(output / "results.json")
        return
    args.output = output / "startup-crop"
    args.output.mkdir()
    result = {"startupCrop": qualify_startup_crop(args, True)}
    if args.include_in_order:
        args.output = output / "startup-crop-in-order"
        args.output.mkdir()
        result["startupCropInOrder"] = qualify_startup_crop(args, False)
    for reordered in ([True, False] if args.include_in_order else [True]):
        args.output = output / ("midstream-crop" if reordered else "midstream-crop-in-order")
        args.output.mkdir()
        result["midstreamCrop" if reordered else "midstreamCropInOrder"] = qualify_midstream_crop(args, reordered)
        label = "reordered" if reordered else "in-order"
        args.output = output / label
        args.output.mkdir()
        source, reference = make_fixture(args, reordered)
        result[label] = qualify(args, source, reference, reordered)
    write_json(output / "results.json", result)
    print(output / "results.json")


if __name__ == "__main__":
    main()

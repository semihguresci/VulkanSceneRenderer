#!/usr/bin/env python3
"""Verify live Vulkan recovery when an H.264 IDR reuses older SPS and PPS IDs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import threading
from uuid import UUID

from h264_rtsp_test_publisher import CLOCK, H264RtspTestPublisher
from live_camera_rtsp_runtime_regression import NO_WINDOW, require, write_json
from rtsp_video_hardware_regression import color_delta, command, read_probe


WIDTH, HEIGHT = 192, 112
RATE = 8
STEP = CLOCK // RATE
SEGMENT_FRAMES = 3 * RATE
RETURN_FRAME = 2 * SEGMENT_FRAMES
FRAME_COUNT = 3 * SEGMENT_FRAMES
PROGRESSIVE_ID, INTERLACED_ID = 3, 5
START_CODE = b"\x00\x00\x00\x01"


def annex_b(units):
    return b"".join(START_CODE + nal for unit in units for nal in unit)


def h264_access_units(path):
    units = []
    for nal in re.split(b"\x00\x00(?:\x00)?\x01", path.read_bytes())[1:]:
        if nal[0] & 31 == 9:  # Every encoded access unit begins with an AUD.
            units.append([])
        require(units, f"Missing first H.264 access-unit delimiter in {path.name}")
        units[-1].append(nal)
    return units


def unsigned_exp_golomb_prefix(payload, count):
    rbsp = payload[:96].replace(b"\0\0\3", b"\0\0")
    bits = "".join(f"{byte:08b}" for byte in rbsp)
    result = []
    offset = 0
    for _ in range(count):
        first_one = bits.index("1", offset)
        end = first_one + (first_one - offset) + 1
        result.append(int(bits[first_one:end], 2) - 1)
        offset = end
    return result


def inspect_unit(unit):
    return {
        "types": [nal[0] & 31 for nal in unit],
        "sps": [{"id": unsigned_exp_golomb_prefix(nal[4:], 1)[0], "profile": nal[1], "level": nal[3]}
                for nal in unit if nal[0] & 31 == 7],
        "pps": [unsigned_exp_golomb_prefix(nal[1:], 2) for nal in unit if nal[0] & 31 == 8],
        "slicePpsIds": [unsigned_exp_golomb_prefix(nal[1:], 3)[-1] for nal in unit if nal[0] & 31 in (1, 5)],
    }


def write_segment(args, label, color, parameter_id, *, interlaced=False, idr_color=None):
    output = args.output / f"{label}.264"
    filters = ["format=yuv420p"]
    if idr_color:
        filters.append(f"drawbox=color={idr_color}:t=fill:enable='eq(n,0)'")
    options = []
    x264 = f"sps-id={parameter_id}:repeat-headers=1:open-gop=0:aud=1"
    if interlaced:
        filters.append("setfield=tff")
        options = ["-flags", "+ilme+ildct"]
        x264 += ":tff=1"
    command([args.ffmpeg, "-nostdin", "-v", "error", "-f", "lavfi", "-i", f"color=c={color}:s={WIDTH}x{HEIGHT}:r={RATE}",
             "-frames:v", str(SEGMENT_FRAMES), "-vf", ",".join(filters), "-an", "-c:v", "libx264", "-threads", "1",
             "-profile:v", "high", "-level:v", "3.1", "-pix_fmt", "yuv420p", "-preset", "veryfast", "-tune", "zerolatency",
             "-bf", "0", "-g", str(RATE), "-sc_threshold", "0", *options, "-x264-params", x264, "-f", "h264", output])
    units = h264_access_units(output)
    require(len(units) == SEGMENT_FRAMES, f"Wrong access-unit count in {output.name}")
    for index, unit in enumerate(units):
        info = inspect_unit(unit)
        require(info["slicePpsIds"] == [parameter_id] and (5 in info["types"]) == (index % RATE == 0), info)
        if index % RATE == 0:
            require(info["sps"] == [{"id": parameter_id, "profile": 100, "level": 31}]
                    and info["pps"] == [[parameter_id, parameter_id]], info)
    return units


def decode_reference(args, source):
    timed = source.with_suffix(".mkv")
    command([args.ffmpeg, "-nostdin", "-v", "error", "-fflags", "+genpts", "-framerate", str(RATE), "-f", "h264",
             "-i", source, "-map", "0:v:0", "-c:v", "copy", timed])
    data = json.loads(command([args.ffprobe, "-v", "error", "-select_streams", "v:0", "-show_entries",
                               "stream=codec_name,time_base:frame=pts,key_frame,pix_fmt,width,height,interlaced_frame",
                               "-of", "json", timed]))
    require(data["streams"] == [{"codec_name": "h264", "time_base": "1/1000"}], data["streams"])
    pixels = command([args.ffmpeg, "-nostdin", "-v", "error", "-xerror", "-hwaccel", "none", "-i", timed, "-an",
                      "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"])
    stride = WIDTH * HEIGHT * 3
    center = (HEIGHT // 2 * WIDTH + WIDTH // 2) * 3
    frames = data["frames"]
    require(len(frames) == FRAME_COUNT and len(pixels) == stride * FRAME_COUNT, f"FFmpeg lost frames in {source.name}")
    for index, frame in enumerate(frames):
        require(frame["pts"] == index * (1000 // RATE) and (frame["width"], frame["height"]) == (WIDTH, HEIGHT)
                and frame["pix_fmt"] == "yuv420p" and bool(frame["key_frame"]) == (index % RATE == 0)
                and bool(frame["interlaced_frame"]) == (SEGMENT_FRAMES <= index < RETURN_FRAME), frame)
        start = stride * index + center
        frame["rgb"] = list(pixels[start:start + 3])
    return frames, hashlib.sha256(pixels).hexdigest()


def make_fixture(args):
    first = write_segment(args, "progressive", "red", PROGRESSIVE_ID)
    middle = write_segment(args, "interlaced", "green", INTERLACED_ID, interlaced=True, idr_color="blue")
    final = write_segment(args, "return", "yellow", PROGRESSIVE_ID, idr_color="magenta")
    first_parameters = [nal for nal in first[0] if nal[0] & 31 in (7, 8)]
    require(first_parameters == [nal for nal in final[0] if nal[0] & 31 in (7, 8)],
            "The returning pair must be byte-identical to the originally announced pair")
    # Strip only repeated SPS/PPS from the return. In the actual RTSP payload the
    # decoder must still receive the same slice bytes and identify the earlier PPS.
    variants = {
        "repeated-headers": first + middle + final,
        "reused-ids": first + middle + [[nal for nal in unit if nal[0] & 31 not in (7, 8)] for unit in final],
    }
    references = {}
    for label, units in variants.items():
        path = args.output / f"{label}.264"
        path.write_bytes(annex_b(units))
        references[label] = decode_reference(args, path)
    require(references["repeated-headers"] == references["reused-ids"],
            "Independent FFmpeg changed decoded pixels or PTS when the old IDs were reused")
    frames, pixel_hash = references["reused-ids"]
    write_json(args.output / "independent-source.json", {"frames": frames, "rgbSha256": pixel_hash,
               "returnIdr": inspect_unit(variants["reused-ids"][RETURN_FRAME])})
    return variants, frames


def fnv1a64(data):
    value = 14695981039346656037
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value


def expected_packets(units):
    return [{"bytes": len(raw), "payloadHash": fnv1a64(raw), "idr": 5 in info["types"],
             "pts": index * STEP, **info}
            for index, unit in enumerate(units) for raw, info in [(annex_b([unit]), inspect_unit(unit))]]


def exact_pts(row, expected):
    # FFmpeg RTSP may omit the first native PTS. RTP-Info sets its wire PTS to 0;
    # the exact packet hash and matching arrival still identify that first frame.
    return row["pts"] == expected or (expected == 0 and row["pts"] is None)


def run_probe(args, label, backend, units, reference):
    log = args.output / f"{label}.log"
    with H264RtspTestPublisher(units, RATE) as server:
        thread = threading.Thread(target=server.handle_request, daemon=True)
        thread.start()
        env = dict(os.environ, CONTAINER_VIDEO_DECODE=backend, CONTAINER_VIDEO_DECODE_DEVICE=str(args.device))
        try:
            with log.open("wb") as stream:
                result = subprocess.run([args.media_probe, "--rtsp", server.url], env=env, cwd=args.media_probe.parent,
                                        stdin=subprocess.DEVNULL, stdout=stream, stderr=subprocess.STDOUT, timeout=30,
                                        creationflags=NO_WINDOW)
        finally:
            thread.join(timeout=3)
            write_json(args.output / f"{label}.publisher.json", server.trace)
        require(not thread.is_alive() and not server.trace.get("serverError") and
                server.trace["control"] == ["OPTIONS", "DESCRIBE", "SETUP", "PLAY"], server.trace)
        sent = server.trace["sentAccessUnits"]
    packets, frames = read_probe(log)
    expected = expected_packets(units)
    require(len(packets) <= FRAME_COUNT, f"{label} duplicated the packet tap")
    for packet, expected_packet in zip(packets, expected):
        require(exact_pts(packet, expected_packet["pts"]) and all(packet[key] == expected_packet[key]
                for key in ("idr", "bytes", "payloadHash")), f"{label} changed the tapped AU: {packet}, {expected_packet}")
    require(result.returncode == 0 and len(packets) == len(frames) == sent == FRAME_COUNT,
            f"{label} exited {result.returncode} with {len(frames)} of {FRAME_COUNT} pictures and {len(packets)} matching taps. "
            f"Last tapped PTS: {packets[-1]['pts'] if packets else None}. See {log}")
    for frame, independent, packet, expected_packet in zip(frames, reference, packets, expected, strict=True):
        require(exact_pts(frame, expected_packet["pts"]) and frame["timeBase"] == {"numerator": 1, "denominator": CLOCK}
                and (frame["width"], frame["height"]) == (WIDTH, HEIGHT) and frame["rgbaBytes"] == WIDTH * HEIGHT * 4
                and frame["receiveIsPacket"] and frame["receivedNs"] == packet["receivedNs"] > 0
                and color_delta(frame["rgb"], independent["rgb"]) <= 4, f"{label} changed or lost an independent frame: {frame}")
    return packets, frames


def check_vulkan(frames):
    native = frames[0]["hardware"]
    software = frames[SEGMENT_FRAMES]["hardware"]
    uuid = native.get("vulkanDeviceUuid")
    require(native["backend"] == "vulkan" and native["surfaceLimit"] == 32 and uuid and UUID(uuid).int, native)
    require(software["backend"] == "software" and software["surfaceLimit"] == 0
            and software.get("vulkanDeviceUuid") == uuid
            and "progressive 8-bit 4:2:0 H.264" in software["reason"], software)
    for index, frame in enumerate(frames):
        expected = software if SEGMENT_FRAMES <= index < RETURN_FRAME else native
        require(frame["hardware"] == expected, f"Wrong decoder at frame {index}: {frame}")
    return uuid


def qualify(args, units, reference):
    software_packets, software = run_probe(args, "software-reused-ids", "software", units["reused-ids"], reference)
    require(all(frame["hardware"]["backend"] == "software" and frame["hardware"]["surfaceLimit"] == 0
                for frame in software), "The direct control used hardware decoding")
    _, control = run_probe(args, "vulkan-repeated-headers", "vulkan", units["repeated-headers"], reference)
    uuid = check_vulkan(control)
    vulkan_packets, vulkan = run_probe(args, "vulkan-reused-ids", "vulkan", units["reused-ids"], reference)
    require(check_vulkan(vulkan) == uuid, "The two Vulkan runs selected different devices")
    keys = ("idr", "bytes", "payloadHash", "pts")
    require(all(tuple(a[k] for k in keys) == tuple(b[k] for k in keys)
                for a, b in zip(vulkan_packets, software_packets, strict=True)), "Vulkan changed the recorder tap")
    returning = expected_packets(units["reused-ids"])[RETURN_FRAME]
    require(returning["idr"] and not returning["sps"] and not returning["pps"]
            and returning["slicePpsIds"] == [PROGRESSIVE_ID], returning)
    return {"probeSha256": hashlib.sha256(args.media_probe.read_bytes()).hexdigest(), "vulkanDeviceUuid": uuid,
            "framesPerRun": FRAME_COUNT, "fallbackPts": SEGMENT_FRAMES * STEP, "returnIdr": returning,
            "softwareReturnFrame": software[RETURN_FRAME], "repeatedHeadersReturnFrame": control[RETURN_FRAME],
            "reusedIdsReturnFrame": vulkan[RETURN_FRAME]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--media-probe", type=Path, help="Native FFmpeg-enabled video_hardware_probe")
    parser.add_argument("--ffmpeg", type=Path, required=True, help="Independent FFmpeg with libx264")
    parser.add_argument("--ffprobe", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True, help="New directory for capture and evidence")
    parser.add_argument("--device", type=int, default=0, help="Vulkan device ordinal")
    parser.add_argument("--generate-only", action="store_true", help="Generate and independently decode the fixture without a GPU")
    args = parser.parse_args()
    if args.device < 0 or (args.media_probe is None and not args.generate_only):
        parser.error("Native runs require a media probe and a nonnegative device ordinal")
    args.ffmpeg = args.ffmpeg.resolve(strict=True)
    args.ffprobe = args.ffprobe.resolve(strict=True)
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    units, reference = make_fixture(args)
    if not args.generate_only:
        args.media_probe = args.media_probe.resolve(strict=True)
        result = qualify(args, units, reference)
        write_json(args.output / "results.json", result)
        print(args.output / "results.json")
    else:
        print(args.output / "independent-source.json")


if __name__ == "__main__":
    main()

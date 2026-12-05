#!/usr/bin/env python3
"""Verify two real H.264 RTSP cameras and an independent camera reconnect."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import socket
from statistics import median
import subprocess
import time

from display_capture_test_support import validation_log_error


CAMERA_A = ("robot-a", "rgb")
CAMERA_B = ("robot-b", "rgb")
LAYOUT_A = (128, 72)
LAYOUT_B = (192, 108)
NEW_LAYOUT_A = (160, 90)
FPS_A = 12
FPS_B = 24
FPS_NEW_A = 16
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
VALIDATION_LAYER = "VK_LAYER_KHRONOS_validation"


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def loopback_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def stop_owned(child):
    if child.poll() is not None:
        return
    child.terminate()
    try:
        child.wait(timeout=3)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait(timeout=3)


def start(stack, output, name, args, env=None):
    with (output / (name + ".log")).open("wb") as stream:
        child = subprocess.Popen(
            args,
            cwd=output,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=stream,
            stderr=subprocess.STDOUT,
            creationflags=NO_WINDOW,
        )
    stack.callback(stop_owned, child)
    return child


def start_relay(stack, args, port):
    config = args.output / "mediamtx.yml"
    config.write_text(
        f"rtspAddress: 127.0.0.1:{port}\n"
        "rtspTransports: [tcp]\n"
        "rtmp: false\nhls: false\nwebrtc: false\nsrt: false\nmoq: false\n"
        "paths:\n  front: {}\n  rear: {}\n",
        encoding="utf-8",
    )
    relay = start(stack, args.output, "mediamtx", [args.mediamtx, config])
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        require(relay.poll() is None, "MediaMTX stopped before opening its listener")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                return
        except OSError:
            time.sleep(0.05)
    raise AssertionError("MediaMTX did not open its loopback RTSP listener")


def publish(stack, args, name, url, layout, fps, color):
    width, height = layout
    return start(
        stack,
        args.output,
        name,
        [
            args.ffmpeg, "-nostdin", "-hide_banner", "-loglevel", "warning",
            "-re", "-f", "lavfi", "-i", f"color=c={color}:s={width}x{height}:r={fps}",
            "-an", "-c:v", "libx264", "-threads", "1", "-pix_fmt", "yuv420p",
            "-preset", "ultrafast", "-tune", "zerolatency", "-bf", "0", "-g", str(fps),
            "-f", "rtsp", "-rtsp_transport", "tcp", url,
        ],
    )


def probe_stream(args, url, layout, fps, name):
    command = [
        args.ffprobe, "-v", "error", "-rtsp_transport", "tcp", "-timeout", "2200000",
        "-analyzeduration", "800000", "-select_streams", "v:0", "-read_intervals", "%+1.4",
        "-show_entries", "stream=codec_name,width,height:packet=pts_time",
        "-of", "json", url,
    ]
    error = ""
    for _ in range(3):
        response = subprocess.run(
            command, capture_output=True, timeout=7, check=False, creationflags=NO_WINDOW
        )
        if response.returncode != 0:
            error = response.stderr.decode("utf-8", errors="replace").strip()
            time.sleep(0.2)
            continue
        result = json.loads(response.stdout)
        write_json(args.output / (name + ".ffprobe.json"), result)
        stream, = result["streams"]
        require(stream["codec_name"] == "h264", f"{name} did not publish H.264")
        require((stream["width"], stream["height"]) == layout, f"{name} layout differs")
        times = [float(packet["pts_time"]) for packet in result["packets"] if "pts_time" in packet]
        steps = [right - left for left, right in zip(times, times[1:])]
        require(len(steps) >= fps, f"{name} did not publish a second of timestamped packets")
        measured_fps = 1.0 / median(steps)
        require(abs(measured_fps - fps) < 0.1, f"{name} packet timing implies {measured_fps} fps")
        return {"width": layout[0], "height": layout[1], "measuredFps": measured_fps}
    raise AssertionError(f"ffprobe failed for {name}: {error}")


def camera_config(port):
    return {
        "version": 1,
        "feeds": [
            {
                "robotId": identity[0],
                "cameraId": identity[1],
                "source": "rtsp",
                "url": f"rtsp://127.0.0.1:{port}/{path}",
                "staleMs": 600,
                "retryMs": 300,
                "openTimeoutMs": 3000,
                "readTimeoutMs": 2500,
            }
            for identity, path in [(CAMERA_A, "front"), (CAMERA_B, "rear")]
        ],
    }


def read_telemetry(path, identities=(CAMERA_A, CAMERA_B)):
    if not path.is_file():
        return []
    rows = []
    for line in path.read_bytes().split(b"\n")[:-1]:
        document = json.loads(line)
        feeds = document["feeds"]
        indexed = {(feed["robotId"], feed["cameraId"]): feed for feed in feeds}
        require(len(feeds) == len(indexed) == len(identities), "Telemetry lost independent camera identities")
        require(set(indexed) == set(identities), "Telemetry reported unexpected identities")
        rows.append((document["elapsedMs"], indexed))
    return rows


def await_telemetry(child, path, predicate, description, timeout=7.0, identities=(CAMERA_A, CAMERA_B)):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        rows = read_telemetry(path, identities)
        for row in rows:
            if predicate(row):
                return row
        require(child.poll() is None, f"Native camera probe stopped while waiting for {description}")
        time.sleep(0.05)
    raise AssertionError(f"Native camera probe did not show {description}")


def live(feed, layout):
    return (
        feed["state"] == "live"
        and not feed["stale"]
        and (feed["width"], feed["height"]) == layout
    )


def check_live_clock(feed):
    require(feed["ageMs"] is not None and 0 <= feed["ageMs"] < 600, "Live frame has an invalid age")
    require(type(feed["pts"]) is int, "RTSP decoded PTS is missing or not an integer")
    base = feed["timeBase"]
    require(
        isinstance(base, dict) and base["numerator"] > 0 and base["denominator"] > 0,
        "RTSP media timestamp has no valid time base",
    )
    require(
        type(feed["hostReceiveUnixNs"]) is int
        and abs(feed["hostReceiveUnixNs"] - time.time_ns()) < 60_000_000_000,
        "Host receive time is missing or outside the validation window",
    )
    if feed["acquisition"] is not None:
        check_sender_report_time(feed)
    require(feed["receiveSource"] in {"packet", "decoder"}, "RTSP host receipt origin was not reported")
    require(feed["sourceDrops"] is None, "RTSP inferred an unobservable source drop count")
    require(type(feed["previewDrops"]) is int and feed["previewDrops"] >= 0, "Invalid preview drop count")


def check_sender_report_time(feed):
    acquisition = feed["acquisition"]
    require(
        acquisition["clock"] == "unix" and acquisition["source"] == "rtcpSenderReport",
        "RTSP acquisition has no verified sender-clock provenance",
    )
    sampled = acquisition["nanoseconds"]
    require(type(sampled) is int and sampled != feed["hostReceiveUnixNs"], "Sender and host clocks were conflated")
    require(
        abs(sampled - feed["hostReceiveUnixNs"]) < 30_000_000_000,
        "The loopback sender clock differs implausibly from host receipt",
    )
    return sampled


def sender_report_samples(rows, identity):
    previous_by_connection = {}
    count = 0
    for _, indexed in rows:
        feed = indexed[identity]
        if feed["acquisition"] is None or feed["stale"]:
            continue
        sampled = check_sender_report_time(feed)
        clock_steps = feed["acquisitionClockSteps"]
        require(type(clock_steps) is int and clock_steps >= 0, "Invalid acquisition-clock step counter")
        current = (feed["pts"], sampled, clock_steps)
        previous = previous_by_connection.get(feed["generation"])
        if previous is not None:
            require(current[2] >= previous[2], "Acquisition-clock step counter went backwards")
            if type(previous[0]) is int and type(current[0]) is int and current[0] > previous[0] and current[1] < previous[1]:
                require(current[2] > previous[2], "Acquisition-clock step was not reported independently of media PTS")
        previous_by_connection[feed["generation"]] = current
        count += 1
    return count


def check_color(feed, dominant):
    rgb = feed["centerRgb"]
    require(
        len(rgb) == 3 and all(type(value) is int and 0 <= value <= 255 for value in rgb),
        "Invalid decoded center pixel",
    )
    require(rgb[dominant] > 170, f"Expected a bright camera patch, got {rgb}")
    require(
        all(value < 70 for channel, value in enumerate(rgb) if channel != dominant),
        f"Camera frame pixels do not match the published patch, got {rgb}",
    )


def check_decode_hardware(feed, expected):
    if expected is None:
        return
    hardware = feed.get("decodeHardware") or {}
    require(hardware.get("backend") == expected,
            f"{feed['robotId']}/{feed['cameraId']} selected unexpected decode hardware: {hardware}")
    if expected != "software":
        require(hardware["device"] and 0 < hardware["surfaceLimit"] <= 64,
                f"The native decoding stream did not report a bounded device: {hardware}")


def native_validation_environment(args):
    settings = args.output / "vk_layer_settings.txt"
    settings.write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = dict(os.environ, CONTAINER_VIDEO_DECODE="vulkan", VK_LAYER_PATH=str(args.validation_layer_dir),
               VK_INSTANCE_LAYERS=VALIDATION_LAYER, VK_LOADER_LAYERS_DISABLE="~implicit~",
               VK_LAYER_SETTINGS_PATH=str(settings.parent), VK_LOADER_DEBUG="layer",
               VK_KHRONOS_VALIDATION_VALIDATE_SYNC="true")
    # Keep a caller's loader override or VUID filter out of the strict run.
    for key in ("VK_LOADER_LAYERS_ENABLE", "VK_LAYER_DISABLES", "VK_LAYER_MESSAGE_ID_FILTER",
                "VK_KHRONOS_VALIDATION_MESSAGE_ID_FILTER", "VK_VALIDATION_MESSAGE_ID_FILTER", "VK_MESSAGE_ID_FILTER"):
        env.pop(key, None)
    return env


def inspect_native_validation(log, layer_directory, expected_library):
    messages = log.read_text(encoding="utf-8", errors="replace")
    insertions = re.findall(
        rf'Insert(?:ed)? (instance|device) layer "{VALIDATION_LAYER}" \(([^\r\n]+)\)\s*$',
        messages, re.MULTILINE,
    )
    roles = {role for role, library in insertions if Path(library).resolve() == expected_library}
    errors = validation_log_error(messages)
    return {
        "passed": roles == {"instance", "device"} and not errors,
        "layerDirectory": str(layer_directory),
        "layerLibrary": str(expected_library),
        "instanceLayerLoaded": "instance" in roles,
        "deviceLayerLoaded": "device" in roles,
        "synchronizationValidationRequested": True,
        "validationErrors": errors,
        "uniqueVuids": sorted(set(re.findall(r"\bVUID-[\w-]+", messages))),
        "nativeLog": str(log),
    }


def native_regression(stack, args, config, front, front_url):
    config_path = args.output / "live-cameras.json"
    telemetry = args.output / "native-telemetry.jsonl"
    write_json(config_path, config)
    env = native_validation_environment(args) if args.validation_layer_dir is not None else None
    probe = start(stack, args.output, "native", [
        args.renderer, "--probe-live-cameras", config_path, "22", telemetry,
    ], env=env)
    before_elapsed, before = await_telemetry(
        probe, telemetry, lambda row: live(row[1][CAMERA_A], LAYOUT_A) and live(row[1][CAMERA_B], LAYOUT_B)
        and all(type(feed["pts"]) is int for feed in row[1].values()),
        "both live H.264 cameras",
    )
    sample_elapsed, sample = await_telemetry(
        probe, telemetry,
        lambda row: row[0] >= before_elapsed + 1900
        and live(row[1][CAMERA_A], LAYOUT_A) and live(row[1][CAMERA_B], LAYOUT_B),
        "two seconds of simultaneous live camera delivery",
    )
    for identity, expected_fps, channel in [(CAMERA_A, FPS_A, 0), (CAMERA_B, FPS_B, 1)]:
        start_feed, sample_feed = before[identity], sample[identity]
        check_live_clock(sample_feed)
        check_color(sample_feed, channel)
        check_decode_hardware(start_feed, args.expected_decode_backend)
        check_decode_hardware(sample_feed, args.expected_decode_backend)
        require(sample_feed["generation"] == start_feed["generation"], "Stable camera layout changed generation")
        require(sample_feed["pts"] > start_feed["pts"], "Stable camera PTS did not advance")
        require(sample_feed["hostReceiveUnixNs"] > start_feed["hostReceiveUnixNs"], "Host receipt did not advance")
        rate = 1000 * (sample_feed["frames"] - start_feed["frames"]) / (sample_elapsed - before_elapsed)
        require(abs(rate - expected_fps) < 4.0, f"{identity} delivered {rate:.1f} fps, expected {expected_fps}")
    require(sample[CAMERA_B]["previewDrops"] > before[CAMERA_B]["previewDrops"], "Fast feed never replaced an unconsumed preview")

    interruption = read_telemetry(telemetry)[-1][0]
    stop_owned(front)
    down_elapsed, down = await_telemetry(
        probe, telemetry,
        lambda row: row[0] > interruption and row[1][CAMERA_A]["stale"]
        and row[1][CAMERA_A]["state"] != "live" and live(row[1][CAMERA_B], LAYOUT_B),
        "a stale/disconnected front camera while the rear camera remains live",
    )
    await_telemetry(
        probe, telemetry,
        lambda row: row[0] >= down_elapsed + 700 and row[1][CAMERA_A]["stale"]
        and live(row[1][CAMERA_B], LAYOUT_B),
        "a sustained front-camera interruption with uninterrupted rear delivery",
    )
    publish(stack, args, "front-reconnected", front_url, NEW_LAYOUT_A, FPS_NEW_A, "blue")
    recovered_elapsed, recovered = await_telemetry(
        probe, telemetry,
        lambda row: row[0] > down_elapsed and live(row[1][CAMERA_A], NEW_LAYOUT_A)
        and live(row[1][CAMERA_B], LAYOUT_B) and type(row[1][CAMERA_A]["pts"]) is int,
        "a reconnected front camera with a new resolution",
    )
    require(recovered[CAMERA_A]["generation"] > sample[CAMERA_A]["generation"], "New layout retained old generation")
    require(recovered[CAMERA_A]["reconnects"] > sample[CAMERA_A]["reconnects"], "Front disconnect did not count")
    check_live_clock(recovered[CAMERA_A])
    check_color(recovered[CAMERA_A], 2)
    check_decode_hardware(recovered[CAMERA_A], args.expected_decode_backend)

    timeline = [
        feeds[CAMERA_B] for elapsed, feeds in read_telemetry(telemetry)
        if interruption <= elapsed <= recovered_elapsed
    ]
    require(len(timeline) >= 7, "Too few independent rear camera samples across the interruption")
    require(all(live(feed, LAYOUT_B) for feed in timeline), "Rear camera interrupted during front reconnect")
    for feed in timeline:
        check_decode_hardware(feed, args.expected_decode_backend)
    for previous, current in zip(timeline, timeline[1:]):
        require(current["generation"] == previous["generation"], "Rear camera generation reset")
        require(current["reconnects"] == previous["reconnects"], "Rear camera reconnected")
        require(current["frames"] >= previous["frames"] and current["pts"] >= previous["pts"], "Rear timestamp went backwards")
    require(
        timeline[-1]["frames"] - timeline[0]["frames"] >= 12 and timeline[-1]["pts"] > timeline[0]["pts"],
        "Rear camera stopped advancing",
    )
    check_color(recovered[CAMERA_B], 1)

    require(probe.wait(timeout=24) == 0, "Native camera probe returned an error")
    rows = read_telemetry(telemetry)
    result = {
        "firstConcurrentLiveMs": before_elapsed,
        "firstFrontDisconnectedMs": down_elapsed,
        "firstFrontRecoveredMs": recovered_elapsed,
        "frontBefore": before[CAMERA_A],
        "frontDisconnected": down[CAMERA_A],
        "frontRecovered": recovered[CAMERA_A],
        "rearSamplesAcrossReconnect": len(timeline),
        "rearBefore": timeline[0],
        "rearAfter": timeline[-1],
        "frontSenderReportSamples": sender_report_samples(rows, CAMERA_A),
        "rearSenderReportSamples": sender_report_samples(rows, CAMERA_B),
    }
    if args.validation_layer_dir is not None:
        result["vulkanValidation"] = inspect_native_validation(
            args.output / "native.log", args.validation_layer_dir, args.validation_layer_library,
        )
    return result


def verify_credentials(stack, args, config, port):
    sentinels = ["camera-test-username", "camera-test-password", "camera-test-token"]
    username, password, token = sentinels
    address = f"rtsp://{username}:{password}@127.0.0.1:{port}/missing?token={token}"
    feed = dict(config["feeds"][0])
    feed["url"] = address
    settings = args.output / "invalid-inline-auth.json"
    telemetry = args.output / "invalid-inline-auth.jsonl"
    write_json(settings, {"version": 1, "feeds": [feed]})
    process = start(stack, args.output, "invalid-inline-auth", [
        args.renderer, "--probe-live-cameras", settings, "2", telemetry,
    ])
    require(process.wait(timeout=5) != 0 and not telemetry.exists(), "Inline RTSP credentials were accepted")

    del feed["url"]
    env_name = "CONTAINER_TEST_RTSP_CAMERA_URL"
    feed["urlEnv"] = env_name
    settings = args.output / "environment-auth.json"
    telemetry = args.output / "environment-auth.jsonl"
    write_json(settings, {"version": 1, "feeds": [feed]})
    process = start(stack, args.output, "environment-auth", [
        args.renderer, "--probe-live-cameras", settings, "2", telemetry,
    ], env=dict(os.environ, **{env_name: address}))
    require(process.wait(timeout=5) == 0, "Environment-provided RTSP setting was rejected")
    samples = [feed[CAMERA_A] for _, feed in read_telemetry(telemetry, (CAMERA_A,))]
    require(
        any(feed["state"] == "reconnecting" and feed["stale"] for feed in samples),
        "A missing authenticated test path did not report a safe reconnect",
    )
    for path in ["invalid-inline-auth.log", "environment-auth.log", telemetry.name]:
        contents = (args.output / path).read_text(encoding="utf-8")
        require(all(marker not in contents for marker in sentinels), f"RTSP credentials leaked in {path}")
    return {"inlineRejected": True, "environmentFailureRedacted": True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ["mediamtx", "ffmpeg", "ffprobe", "output"]:
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--renderer", type=Path, help="Omit to verify the relay and publishers only")
    parser.add_argument("--expected-decode-backend", choices=("software", "vulkan", "cuda"),
                        help="Require this native decoder on both feeds across the resize and reconnect")
    parser.add_argument("--validation-layer-dir", type=Path,
                        help="Require Vulkan decode with Khronos validation and synchronization checks from this SDK layer directory")
    args = parser.parse_args()
    if args.validation_layer_dir is not None:
        if args.renderer is None or args.expected_decode_backend not in (None, "vulkan"):
            parser.error("--validation-layer-dir requires --renderer and the Vulkan decode backend")
        args.expected_decode_backend = "vulkan"
        try:
            args.validation_layer_dir = args.validation_layer_dir.resolve(strict=True)
            manifest = args.validation_layer_dir / "VkLayer_khronos_validation.json"
            layer = json.loads(manifest.read_bytes())["layer"]
            args.validation_layer_library = (args.validation_layer_dir / layer["library_path"]).resolve(strict=True)
            if layer["name"] != VALIDATION_LAYER or not args.validation_layer_library.is_file():
                raise ValueError(f"Invalid Khronos validation layer manifest: {manifest}")
        except (OSError, KeyError, TypeError, ValueError) as error:
            parser.error(f"Could not select the Khronos validation layer: {error}")
    args.output = args.output.resolve()
    for name in ["mediamtx", "ffmpeg", "ffprobe", "renderer"]:
        executable = getattr(args, name)
        if executable is not None:
            setattr(args, name, executable.resolve(strict=True))
    args.output.mkdir(parents=True, exist_ok=False)

    port = loopback_port()
    config = camera_config(port)
    front_url, rear_url = (feed["url"] for feed in config["feeds"])
    with ExitStack() as stack:
        start_relay(stack, args, port)
        front = publish(stack, args, "front", front_url, LAYOUT_A, FPS_A, "red")
        rear = publish(stack, args, "rear", rear_url, LAYOUT_B, FPS_B, "lime")
        with ThreadPoolExecutor(max_workers=2) as pool:
            front_result = pool.submit(probe_stream, args, front_url, LAYOUT_A, FPS_A, "front")
            rear_result = pool.submit(probe_stream, args, rear_url, LAYOUT_B, FPS_B, "rear")
            report = {"front": front_result.result(), "rear": rear_result.result()}
        require(front.poll() is None and rear.poll() is None, "An initial publisher exited unexpectedly")
        if args.renderer is not None:
            report["native"] = native_regression(stack, args, config, front, front_url)
            report["credentials"] = verify_credentials(stack, args, config, port)
        else:
            stop_owned(front)
            publish(stack, args, "front-reconnected", front_url, NEW_LAYOUT_A, FPS_NEW_A, "blue")
        with ThreadPoolExecutor(max_workers=2) as pool:
            front_result = pool.submit(probe_stream, args, front_url, NEW_LAYOUT_A, FPS_NEW_A, "front-reconnected")
            rear_result = pool.submit(probe_stream, args, rear_url, LAYOUT_B, FPS_B, "rear-after-reconnect")
            report.update(frontReconnected=front_result.result(), rearAfterReconnect=rear_result.result())
        require(rear.poll() is None, "Rear publisher exited during the front publisher restart")
    write_json(args.output / "result.json", report)
    if args.validation_layer_dir is not None:
        validation = report["native"]["vulkanValidation"]
        require(validation["passed"], f"Vulkan decoder validation failed: {validation}")
    print(f"Live RTSP camera regression passed. Evidence written to {args.output}")


if __name__ == "__main__":
    main()

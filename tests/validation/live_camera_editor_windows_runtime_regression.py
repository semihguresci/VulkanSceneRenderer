"""Verify independent live camera GPU previews in the native Windows editor."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
from tempfile import mkdtemp
import time

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import PROBE_HEADER, compile_copy, replace_once
from live_camera_ros_runtime_regression import check_snapshot, graph_snapshot, publish_snapshot
from live_camera_rtsp_runtime_regression import (
    CAMERA_A, FPS_A, LAYOUT_A, camera_config, check_color, live, loopback_port, publish, start_relay, write_json,
)
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja


ROS_STALE_MS = 3500


def build_probe(build, work):
    ninja = release_ninja(build)
    app_path = REPO / "src/app/Application.cpp"
    app = replace_once(app_path.read_text(encoding="utf-8"), "#include <dwmapi.h>",
                       f'#include <dwmapi.h>\n#include "{PROBE_HEADER.as_posix()}"')
    app = replace_once(app, "  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {",
                       "  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n"
                       "  while (!window_->shouldClose()) {")
    app = replace_once(app, "    window_->pollEvents();\n    renderer_->processInput(dt);",
                       "    window_->pollEvents();\n    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n"
                       "    renderer_->processInput(dt);")
    app = replace_once(app, "    renderer_->drawFrame(framebufferResized_);\n"
                       "    if (renderer_->gfxCaptureComplete()) break;",
                       "    renderer_->drawFrame(framebufferResized_);\n"
                       "    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n"
                       "    if (renderer_->gfxCaptureComplete()) break;")
    obj = compile_copy(ninja, build, work, app_path, app,
                       "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj")
    return link_probe(ninja, build, work, [obj])


def capture_panel(editor, name):
    screenshot = editor.capture(name)
    receipt = screenshot.with_suffix(".png.capture.json")
    editor.wait("editor screenshot receipt", receipt.is_file, timeout=15)
    assert json.loads(receipt.read_bytes())["includesUi"], receipt
    return str(screenshot)


def exercise(editor, snapshot, ros_id, first, final):
    telemetry = editor.work / "live-cameras.telemetry.json"
    # Pipeline creation on a cold editor start can take longer than a camera
    # reconnect. Start feed deadlines once the native frame loop is running.
    editor.keyboard("wait", frames=2)

    def observe():
        editor.keyboard("telemetry", path=str(telemetry))
        data = json.loads(telemetry.read_bytes())
        rows = data.get("liveCameras")
        if not rows:
            return None
        feeds = {(feed["robotId"], feed["cameraId"]): feed for feed in rows}
        assert len(rows) == 2 and set(feeds) == {CAMERA_A, ros_id}, rows
        assert feeds[CAMERA_A]["source"] == "rtsp" and feeds[ros_id]["source"] == "ros2", rows
        return data, feeds[CAMERA_A], feeds[ros_id]

    def wait(description, predicate, timeout=20):
        def find():
            state = observe()
            return state if state and predicate(*state[1:]) else None
        return editor.wait(description, find, timeout=timeout)

    def rtsp_ready(feed):
        return live(feed, LAYOUT_A) and feed["presentedSerial"] > 0

    wait("presented RTSP image and waiting ROS tile", lambda rtsp, ros: rtsp_ready(rtsp) and
         ros["state"] == "waiting" and ros["presentedSerial"] == 0)
    arrival = time.time_ns()
    publish_snapshot(snapshot, first[0])
    initial = first[1]
    ready = wait("both native camera previews presented", lambda rtsp, ros: rtsp_ready(rtsp) and
                 live(ros, (initial["width"], initial["height"])) and ros["presentedSerial"] > 0)
    check_color(ready[1], 0)
    check_snapshot(ready[2], initial, first[2], arrival)
    assert 0 <= ready[2]["ageMs"] < ROS_STALE_MS, ready[2]
    fresh_image = capture_panel(editor, "live-cameras-presented.png")

    aged = wait("ROS stream stale while the RTSP preview keeps advancing", lambda rtsp, ros: rtsp_ready(rtsp) and
                rtsp["presentedSerial"] > ready[1]["presentedSerial"] + 1 and
                ros["stale"] and ros["ageMs"] is not None and ros["ageMs"] >= ROS_STALE_MS)
    assert aged[2]["presentedSerial"] == ready[2]["presentedSerial"], aged[2]
    assert aged[2]["calibrationId"] == ready[2]["calibrationId"], aged[2]
    stale_image = capture_panel(editor, "live-cameras-one-stale.png")

    arrival = time.time_ns()
    publish_snapshot(snapshot, final[0])
    updated = final[1]
    recovered = wait("updated ROS preview presented at its new resolution", lambda rtsp, ros: rtsp_ready(rtsp) and
                     live(ros, (updated["width"], updated["height"])) and
                     ros["presentedSerial"] > aged[2]["presentedSerial"])
    check_snapshot(recovered[2], updated, final[2], arrival)
    assert recovered[2]["generation"] > ready[2]["generation"], recovered[2]
    recovered_image = capture_panel(editor, "live-cameras-recovered.png")
    return {
        "build": recovered[0]["build"],
        "presented": {"rtsp": ready[1], "ros": ready[2], "screenshot": fresh_image},
        "stale": {"rtsp": aged[1], "ros": aged[2], "screenshot": stale_image},
        "recovered": {"rtsp": recovered[1], "ros": recovered[2], "screenshot": recovered_image},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--ros-fixtures", type=Path, required=True, help="Directory with the genuine ROS graph snapshots.")
    parser.add_argument("--mediamtx", type=Path, required=True)
    parser.add_argument("--ffmpeg", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching instrumented editor executable.")
    parser.add_argument("--expected-revision")
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    fixtures = args.ros_fixtures.resolve(strict=True)
    args.mediamtx = args.mediamtx.resolve(strict=True)
    args.ffmpeg = args.ffmpeg.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="live-camera-editor-", dir=args.output_dir.resolve()))
    args.output = work
    print(f"Native live camera editor evidence {work}", flush=True)
    first = graph_snapshot(fixtures / "ros-front-first.bin")
    final = graph_snapshot(fixtures / "ros-front-final.bin")
    for key in ("robotId", "cameraId", "session", "opticalFrame"):
        assert first[1][key] == final[1][key], key
    assert final[1]["sequence"] > first[1]["sequence"] and final[1]["calibrationId"] != first[1]["calibrationId"]
    ros_id = (first[1]["robotId"], first[1]["cameraId"])
    assert ros_id != CAMERA_A, ros_id
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    snapshot = work / "ros-camera.bin"
    config = work / "live-cameras.json"

    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        rtsp = camera_config(port)["feeds"][0]
        publisher = publish(stack, args, "editor-rtsp-front", rtsp["url"], LAYOUT_A, FPS_A, "red")
        write_json(config, {
            "version": 1,
            "feeds": [rtsp, {"robotId": ros_id[0], "cameraId": ros_id[1], "source": "ros2",
                             "snapshot": snapshot.name, "opticalFrame": first[1]["opticalFrame"],
                             "staleMs": ROS_STALE_MS}],
        })
        options = ["--hidden", "--validation", "--width", "1440", "--height", "1000", "--msaa", "1",
                   "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
                   "--model", str(REPO / "models/validation/cornell_box_local_light.gltf"), "--live-cameras", str(config)]
        editor = CaptureEditor(probe, work / "editor", env, options)
        try:
            result = exercise(editor, snapshot, ros_id, first, final)
            assert publisher.poll() is None, "RTSP loopback publisher stopped"
            if args.expected_revision:
                assert result["build"]["revision"] == args.expected_revision, result["build"]
            editor.close()
        finally:
            if editor.process.poll() is None:
                editor.process.kill()
                editor.process.wait(30)
    write_json(work / "results.json", result)
    print("Native live camera editor smoke passed", flush=True)


if __name__ == "__main__":
    main()

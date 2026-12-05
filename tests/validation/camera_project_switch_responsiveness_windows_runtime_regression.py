"""Keep native project Open responsive while an old RTSP decoder is retiring."""

import argparse
from contextlib import ExitStack
import json
import os
from pathlib import Path
from tempfile import mkdtemp
import time

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import replace_once
from live_camera_rtsp_runtime_regression import (
    FPS_A, LAYOUT_A, camera_config, loopback_port, publish, start_relay,
)
from review_project_windows_runtime_regression import REPO, verify_validation
from review_scene_objects_windows_runtime_regression import Author, VIEWPOINT_XML, build_probe, write_json


GATE_ENV = "CONTAINER_TEST_CAMERA_DECODER_GATE_DIR"
DECODER_GATE = r'''
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
namespace camera_project_switch_test {
void decoderGate() {
  const auto* directory = std::getenv("CONTAINER_TEST_CAMERA_DECODER_GATE_DIR");
  if (!directory || !*directory) return;
  static std::atomic_flag claimed = ATOMIC_FLAG_INIT;
  if (claimed.test_and_set()) return;
  const std::filesystem::path root(directory);
  {
    std::ofstream out(root / "entered.tmp", std::ios::binary);
    out << "{\"phase\":\"hardware-open\",\"source\":\"rtsp\",\"threadId\":\""
        << std::this_thread::get_id() << "\"}\n";
  }
  std::filesystem::rename(root / "entered.tmp", root / "entered.json");
  // Model an in-progress backend call that cannot observe an operation stop.
  // This exists only in the copied decoder TU linked by this native test.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  bool released = false;
  while (!(released = std::filesystem::is_regular_file(root / "release")) &&
         std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  {
    std::ofstream out(root / "exited.tmp", std::ios::binary);
    out << "{\"released\":" << (released ? "true" : "false") << "}\n";
  }
  std::filesystem::rename(root / "exited.tmp", root / "exited.json");
}
}
'''


def build_switch_probe(build, work):
    source = REPO / "src/media/RtspCameraDecoder.cpp"
    code = source.read_text(encoding="utf-8")
    for header in ("H264ParameterSets.h", "VideoAspectRatioFfmpeg.h", "VideoHardwareDecodeFfmpeg.h"):
        code = replace_once(code, f'#include "{header}"', f'#include "{(source.parent / header).as_posix()}"')
    code = DECODER_GATE + code
    code = replace_once(code, "else if (options) hardware.configure(*codec, *decoder, *options, true);",
                        "else if (options) {\n    camera_project_switch_test::decoderGate();\n"
                        "    hardware.configure(*codec, *decoder, *options, true);\n  }")
    probe = build_probe(build, work, extra_sources=[
        (source, code, "src/media/CMakeFiles/VulkanSceneRenderer_video.dir/RtspCameraDecoder.cpp.obj")])
    print(f"PROBE_LINKED {probe}", flush=True)
    return probe


def read_complete(path):
    try:
        return json.loads(path.read_bytes())
    except (OSError, json.JSONDecodeError):
        return None


def await_value(editor, description, predicate, deadline):
    while time.monotonic() < deadline:
        if editor.process.poll() is not None:
            raise AssertionError(f"Editor stopped while waiting for {description}: {editor.log}")
        value = predicate()
        if value is not None and value is not False:
            return value
        time.sleep(.025)
    raise TimeoutError(f"Timed out waiting for {description}")


def issue_keyboard(editor, action, **payload):
    # Use the existing native keyboard protocol, with a bounded nonblocking
    # receipt wait so a red baseline can release its decoder in finally.
    editor.keyboard_sequence += 1
    path = editor.work / f"keyboard-request-{editor.keyboard_sequence}.json"
    staged = path.with_suffix(".tmp")
    write_json(staged, dict(action=action, **payload))
    staged.replace(path)
    return editor.work / f"keyboard-result-{editor.keyboard_sequence}.json"


def receipt(editor, path, deadline):
    result = await_value(editor, path.name, lambda: read_complete(path), deadline)
    assert result["keyboardNavigation"], result
    return result


def snapshot(editor, name, deadline):
    path = editor.work / f"{name}.telemetry.json"
    receipt(editor, issue_keyboard(editor, "telemetry", path=str(path)), deadline)
    return await_value(editor, path.name, lambda: read_complete(path), deadline)


def prepare_open(author, path):
    author.click("File menu")
    author.click("Open Project menu")
    author.enter("Review project path", path)
    return [round(axis) for axis in author.widget(lambda label: label == "Submit project path")]


def assert_held(gate):
    assert (gate / "entered.json").is_file() and not (gate / "exited.json").exists(), gate
    assert not (gate / "release").exists(), gate


def switch_while_held(author, project, position, gate, seconds, report):
    editor = author.editor
    assert_held(gate)
    started = time.monotonic()
    deadline = started + seconds
    response = issue_keyboard(editor, "click", position=position)
    report.update(project=str(project), requestReceipt=str(response), gateHeldAtRequest=True)
    clicked = receipt(editor, response, deadline)
    document = snapshot(editor, project.stem, deadline)
    assert Path(document["reviewProject"]["path"]).resolve() == project, document.get("reviewProject")
    player = document["cameraPlayer"]
    closing = player["workspacesClosing"]
    assert closing >= 1 and player["tiles"] == [], player
    advanced = receipt(editor, issue_keyboard(editor, "wait", frames=3), deadline)
    assert advanced["frame"] > clicked["frame"], (clicked, advanced)
    assert_held(gate)
    report.update(elapsedSeconds=time.monotonic() - started, clickFrame=clicked["frame"],
                  advancedFrame=advanced["frame"], build=document["build"], workspacesClosing=closing,
                  gateHeldAfterNewFrames=True)
    return document


def empty_project(path):
    write_json(path, dict(format="VulkanSceneRendererReviewProject", version=3, sources=[], measurements=[],
                         viewpointXml=VIEWPOINT_XML, viewpointStateXml=VIEWPOINT_XML,
                         selection=None, annotationPaths=[]))


def exercise(args, probe, work):
    gate = work / "decoder-gate"
    gate.mkdir()
    projects = [work / f"empty-project-{index}.vsrproject" for index in (1, 2)]
    for project in projects:
        empty_project(project)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, GATE_ENV: str(gate), "CONTAINER_VIDEO_DECODE": "vulkan",
           "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer", "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    if args.layer_dir:
        env["VK_LAYER_PATH"] = str(args.layer_dir.resolve(strict=True))
    report = dict(passed=False, probe=str(probe), switches=[], gate=str(gate), failure=None)
    editor = None
    error = None
    with ExitStack() as stack:
        port = loopback_port()
        start_relay(stack, args, port)
        feed = camera_config(port)["feeds"][0]
        config = work / "live-cameras.json"
        write_json(config, dict(version=1, feeds=[feed]))
        options = ["--hidden", "--validation", "--width", "1280", "--height", "1000", "--msaa", "1",
                   "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
                   "--render-technique", "deferred-raster", "--sky", "plain", "--live-cameras", str(config),
                   "--review-recovery-dir", str(work / "recovery"),
                   "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
        editor = CaptureEditor(probe, work / "editor", env, options)
        print(f"Native editor PID: {editor.process.pid}; log: {editor.log}", flush=True)
        author = Author(editor)
        try:
            editor.keyboard("wait", frames=3)
            startup = snapshot(editor, "startup", time.monotonic() + 20)
            report["startupBuild"] = startup["build"]
            if args.expected_revision:
                assert startup["build"]["revision"].startswith(args.expected_revision), startup["build"]
            # Delay publication until native startup and dialog preparation are
            # complete, so shader creation cannot consume the bounded gate.
            position = prepare_open(author, projects[0])
            publisher = publish(stack, args, "rtsp-front", feed["url"], LAYOUT_A, FPS_A, "red")

            def entered_gate():
                if publisher.poll() is not None:
                    log = work / "rtsp-front.log"
                    diagnostic = log.read_text(encoding="utf-8", errors="replace") if log.is_file() else ""
                    raise AssertionError(f"RTSP fixture publisher exited {publisher.returncode}: {log}\n{diagnostic}")
                return read_complete(gate / "entered.json")

            entered = await_value(editor, "RTSP hardware-open gate", entered_gate, time.monotonic() + 20)
            assert entered["phase"] == "hardware-open" and entered["source"] == "rtsp", entered
            report["entered"] = entered
            for index, project in enumerate(projects):
                if index:
                    position = prepare_open(author, project)
                row = {}
                report["switches"].append(row)
                document = switch_while_held(author, project, position, gate, args.switch_timeout, row)
                if args.expected_revision:
                    assert document["build"]["revision"].startswith(args.expected_revision), document["build"]
            assert publisher.poll() is None, "The RTSP fixture publisher stopped unexpectedly"
        except BaseException as failure:
            error = failure
            report["failure"] = f"{type(failure).__name__}: {failure}"
            report["gateHeldAtFailure"] = (gate / "entered.json").is_file() and not (gate / "exited.json").exists()
        finally:
            # A failed receipt must release the worker before editor close/join.
            (gate / "release").touch(exist_ok=True)
            try:
                if (gate / "entered.json").exists():
                    report["exited"] = await_value(editor, "safe decoder release", lambda: read_complete(gate / "exited.json"),
                                                   time.monotonic() + 20)
                    assert report["exited"]["released"], report["exited"]
                if report["switches"]:
                    pending = Path(report["switches"][-1]["requestReceipt"])
                    receipt(editor, pending, time.monotonic() + 25)
                deadline = time.monotonic() + 25
                released = snapshot(editor, "after-release", deadline)
                report["releasedBuild"] = released["build"]
                report["afterRelease"] = released.get("reviewProject", {})
                if args.expected_revision:
                    assert released["build"]["revision"].startswith(args.expected_revision), released["build"]
                if report["switches"]:
                    expected = Path(report["switches"][-1]["project"])
                    assert Path(released["reviewProject"]["path"]).resolve() == expected, released["reviewProject"]
                if error is None:
                    attempt = 0

                    def drained():
                        nonlocal attempt
                        attempt += 1
                        state = snapshot(editor, f"retired-{attempt}", deadline)
                        player = state.get("cameraPlayer", {})
                        return state if player.get("workspacesClosing") == 0 and player.get("tiles") == [] else None

                    drained_state = await_value(editor, "old camera workspace retirement", drained, deadline)
                    report["retiredWorkspace"] = drained_state["cameraPlayer"]
                editor.close()
                report["editorExitCode"] = editor.process.returncode
                verify_validation(editor.log)
            except BaseException as cleanup_failure:
                report["cleanupFailure"] = f"{type(cleanup_failure).__name__}: {cleanup_failure}"
                if error is None:
                    error = cleanup_failure
            finally:
                if editor.process.poll() is None:
                    editor.process.kill()
                    editor.process.wait(30)
                report["passed"] = error is None
                write_json(work / "results.json", report)
    if error is not None:
        raise error
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--build-only", action="store_true")
    parser.add_argument("--mediamtx", type=Path)
    parser.add_argument("--ffmpeg", type=Path)
    parser.add_argument("--layer-dir", type=Path)
    parser.add_argument("--expected-revision")
    parser.add_argument("--switch-timeout", type=float, default=8.)
    args = parser.parse_args()
    if not 2 <= args.switch_timeout <= 20:
        parser.error("--switch-timeout must be from 2 to 20 seconds")
    if not args.build_only and (not args.mediamtx or not args.ffmpeg):
        parser.error("--mediamtx and --ffmpeg are required for the local native RTSP test")
    if os.name != "nt":
        print("SKIP: this native replay requires Windows")
        return 77
    args.build_dir = args.build_dir.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="camera-project-switch-", dir=args.output_dir.resolve()))
    args.output = work
    print(f"Project switch evidence: {work}", flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_switch_probe(args.build_dir, work)
    write_json(work / "probe.json", dict(executable=str(probe)))
    if args.build_only:
        return 0
    args.mediamtx, args.ffmpeg = args.mediamtx.resolve(strict=True), args.ffmpeg.resolve(strict=True)
    exercise(args, probe, work)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

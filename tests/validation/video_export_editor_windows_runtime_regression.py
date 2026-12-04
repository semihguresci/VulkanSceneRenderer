"""Verify an offline video export job using the native Windows editor controls."""

import argparse
from fractions import Fraction
import json
import os
from pathlib import Path
import re
import subprocess
from tempfile import mkdtemp

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja
from video_review_windows_runtime_regression import click


PANEL = "Video export"
JOB_FIELD = "Video export job (.json)"
OUTPUT_MP4 = "New video file (.mp4)"
BACKEND_COMBO = "Encoder backend"
OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace video_export_editor_test {
inline nlohmann::json panel;
inline int frame{};
}
"""

EDITOR_STATE = r"""
    video_export_editor_test::frame = ImGui::GetFrameCount();
    video_export_editor_test::panel = {
        {"available", available}, {"docked", ImGui::IsWindowDocked()}, {"jobPath", state.jobPath},
        {"input", state.inputPath}, {"output", state.outputPath},
        {"source", queue ? "renderQueue" : camera ? "recordedCamera" : "liveRgb"},
        {"encoding", h264 ? "h264Mp4" : "ffv1Matroska"}, {"timing", state.variable ? "vfr" : "cfr"},
        {"encoderHardware", state.draft.encoder.hardware
            ? nlohmann::json{{"backend", video::videoHardwareBackendName(state.draft.encoder.hardware->backend)},
                             {"device", state.draft.encoder.hardware->device}} : nlohmann::json(nullptr)},
        {"actualEncodeHardware", status.progress.encodeHardware
            ? video::videoHardwareTelemetry(*status.progress.encodeHardware) : nlohmann::json(nullptr)},
        {"drawnEncodeStatus", drawnEncodeStatus},
        {"width", state.draft.encoder.width}, {"height", state.draft.encoder.height},
        {"includesUi", state.draft.includesUi}, {"orientation", state.draft.flipVertical ? "flipVertical" : "topLeft"},
        {"timeBase", {{"numerator", state.draft.encoder.timeBase.numerator},
                      {"denominator", state.draft.encoder.timeBase.denominator}}},
        {"running", status.running}, {"failed", status.failed}, {"message", status.message},
        {"formError", state.formError}, {"framesWritten", status.progress.framesWritten},
        {"stopReason", status.progress.stopReason}};
"""

ENCODE_STATUS = r"""
    std::string drawnEncodeStatus;
    if (status.progress.encodeHardware) {
      const auto text = "Encode  " + video::videoHardwareLabel(*status.progress.encodeHardware);
      ImGui::TextWrapped("%s", text.c_str());
      const auto* drawList = ImGui::GetWindowDrawList();
      if (ImGui::IsItemVisible() && ImGui::GetItemRectMin().y >= drawList->GetClipRectMin().y &&
          ImGui::GetItemRectMax().y <= drawList->GetClipRectMax().y) drawnEncodeStatus = text;
    }
"""


def build_probe(build, work):
    ninja = release_ninja(build)
    observation = work / "video_export_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    references = f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{observation.as_posix()}"'
    keyboard = work / "video_export_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"),
                         '#include "windows_keyboard_review_observation.h"', references)
    anchor = '      result["frame"] = context->FrameCount;'
    probe = replace_once(probe, anchor,
                         "      if (video_export_editor_test::frame == context->FrameCount)\n"
                         '        result["videoExport"] = video_export_editor_test::panel;\n' + anchor)
    keyboard.write_text(probe, encoding="utf-8")

    app_path = REPO / "src/app/Application.cpp"
    app = replace_once(app_path.read_text(encoding="utf-8"), "#include <dwmapi.h>",
                       f'#include <dwmapi.h>\n#include "{keyboard.as_posix()}"')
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

    gui_path = REPO / "src/utility/GuiManager.cpp"
    gui = replace_once(gui_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                       "#include <imgui_stdlib.h>\n" + references)
    gui = replace_once(gui, "  ImGui::NewFrame();",
                       "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    for expression, label in (
        ('ImGui::BeginMenu("View")', "View menu"),
        ('ImGui::MenuItem("Video export", nullptr, videoExportVisible_)', PANEL),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')

    export_path = REPO / "src/renderer/core/RendererFrontendVideoExport.cpp"
    export = replace_once(export_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                          "#include <imgui_stdlib.h>\n" + references)
    input_widget = 'ImGui::InputTextWithHint("##path", label, &path)'
    export = replace_once(export, input_widget, f"keyboard_review_test::ObserveNativeWidget(label, {input_widget})")
    for label in ("Load settings", "Start export"):
        expression = f'ImGui::Button("{label}")'
        export = replace_once(export, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
    expression = f'ImGui::BeginCombo("{BACKEND_COMBO}", label)'
    export = replace_once(export, expression, f'keyboard_review_test::ObserveNativeWidget("{BACKEND_COMBO}", {expression})')
    expression = 'ImGui::Selectable(choice.label, selected)'
    export = replace_once(export, expression, f'keyboard_review_test::ObserveNativeWidget(choice.label, {expression})')
    encode_status = ('    if (status.progress.encodeHardware)\n'
                     '      ImGui::TextWrapped("Encode  %s", video::videoHardwareLabel(*status.progress.encodeHardware).c_str());')
    export = replace_once(export, encode_status, ENCODE_STATUS + EDITOR_STATE)
    sources = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
        (export_path, export,
         "src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontendVideoExport.cpp.obj"),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, *source) for source in sources])


def read_json(path):
    return json.loads(path.read_bytes())


def fraction(base):
    return Fraction(base["numerator"], base["denominator"])


def stage_job(original, work, *, verify_hardware_selection=False):
    job = read_json(original)
    if job["source"] not in {"renderQueue", "recordedCamera"}:
        raise ValueError("The editor smoke requires an offline renderQueue or recordedCamera job.")
    source = (original.parent / job["input"]).resolve(strict=True)
    movie = work / ("editor-export" + Path(job["output"]).suffix)
    job.update(input=str(source), output=str(movie))
    if verify_hardware_selection:
        if job["encoding"] != "h264Mp4":
            raise ValueError("The encoder-selection replay requires an H.264 MP4 job template.")
        job.pop("encoderBackend", None)
        job.pop("encoderDevice", None)
    path = work / "editor-job.json"
    path.write_text(json.dumps(job, indent=2) + "\n", encoding="utf-8")
    return path, job, movie


def check_receipt(movie, job):
    path = movie.with_suffix(movie.suffix + ".video.json")
    assert movie.stat().st_size > 0, movie
    receipt = read_json(path)
    for key in ("version", "source", "encoding", "width", "height", "timing", "orientation", "color"):
        assert receipt[key] == job[key], (key, receipt)
    assert receipt["includesUi"] is job.get("includesUi", False), receipt
    assert fraction(receipt["requestedTimeBase"]) == fraction(job["timeBase"]), receipt
    assert Path(receipt["input"]) == Path(job["input"]) and Path(receipt["output"]) == movie, receipt
    assert receipt["stopReason"] == "complete", receipt
    assert receipt["droppedQueueFrames"] == receipt["missingSourceFrames"] == 0, receipt

    source = Path(job["input"])
    if job["source"] == "renderQueue":
        manifest = read_json(source)
        originals = [(row["tick"], row["frameIndex"]) for row in manifest["frames"]]
        original_base = fraction(manifest["timeBase"])
    else:
        manifest = read_json(source / "dataset.json")
        originals = []
        for index in range(manifest["frameCount"]):
            frame = read_json(source / f"frame-{index:08d}.json")
            originals.append((frame["tick"], frame["sampleIndex"]))
        rate = (manifest.get("timing") or {}).get("ticksPerSecond")
        if rate is None:
            rate = ((manifest.get("opticalFlow") or {}).get("timing") or {}).get("ticksPerSecond")
        original_base = (fraction(job["sourceTimeBase"]) if "sourceTimeBase" in job
                         else Fraction(1, rate))
    assert originals and receipt["framesWritten"] == len(originals) == len(receipt["frames"]), receipt
    assert receipt["firstSourceTick"] == originals[0][0], receipt
    assert fraction(receipt["sourceTimeBase"]) == original_base, receipt
    assert [(row["sourceTick"], row["frameIndex"]) for row in receipt["frames"]] == originals, receipt

    mux_clock = fraction(receipt["timeBase"])
    if job["timing"] == "cfr":
        frame_rate = fraction(job["frameRate"])
        assert fraction(receipt["frameRate"]) == frame_rate, receipt
        durations = [1 / frame_rate] * len(originals)
    else:
        assert receipt["finalDurationPts"] == job["finalDurationPts"], receipt
        durations = [(second[0] - first[0]) * original_base for first, second in zip(originals, originals[1:])]
        durations.append(job["finalDurationPts"] * fraction(job["timeBase"]))
    elapsed = Fraction()
    for row, duration in zip(receipt["frames"], durations, strict=True):
        assert row["outputPts"] * mux_clock == elapsed and row["durationPts"] * mux_clock == duration, row
        elapsed += duration
    assert receipt["durationPts"] * mux_clock == elapsed, receipt
    return path, receipt


def enter_field(editor, label, value):
    click(editor, label)
    focused = editor.keyboard("wait", frames=2)
    assert focused["wantTextInput"] and focused["navWindow"] == PANEL, focused
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text=str(value))
    editor.keys("Tab")


def load_settings(editor, observe, job_path, job):
    enter_field(editor, JOB_FIELD, job_path)
    click(editor, "Load settings")

    def inspect_load():
        state = observe()
        if not state:
            return None
        assert not state["formError"], state
        return state if state["output"] == job["output"] else None

    loaded = editor.wait("load export job fields", inspect_load, timeout=15)
    assert Path(loaded["jobPath"]) == job_path and not loaded["running"], loaded
    for key in ("input", "source", "encoding", "timing", "width", "height", "orientation", "timeBase"):
        assert loaded[key] == job[key], (key, loaded)
    assert loaded["includesUi"] is job.get("includesUi", False), loaded
    return loaded


def start_export(editor, observe, movie, job):
    click(editor, "Start export")

    def exported():
        state = observe()
        if not state:
            return None
        assert not state["failed"] and not state["formError"], state
        return state if not state["running"] and state["stopReason"] == "complete" and movie.is_file() else None

    finished = editor.wait("complete offline video export", exported, timeout=90)
    receipt_path, receipt = check_receipt(movie, job)
    assert finished["message"].startswith("Saved ") and finished["framesWritten"] == receipt["framesWritten"], finished
    return {"finished": finished, "movie": str(movie), "receipt": str(receipt_path)}, receipt


def decode_frame_hashes(ffmpeg, movie, receipt):
    mux_clock = fraction(receipt["timeBase"])
    decoded = subprocess.run(
        [str(ffmpeg), "-hide_banner", "-nostdin", "-loglevel", "error", "-copyts", "-hwaccel", "none", "-i", str(movie),
         "-map", "0:v:0", "-fps_mode", "passthrough", "-enc_time_base", f"{mux_clock.numerator}:{mux_clock.denominator}",
         "-pix_fmt", "rgb24", "-f", "framehash", "-hash", "sha256", "-"],
        check=True, capture_output=True, text=True, timeout=60, encoding="utf-8").stdout
    lines = decoded.splitlines()
    assert f"#dimensions 0: {receipt['width']}x{receipt['height']}" in lines, decoded
    decoded_clock = Fraction(next(line.removeprefix("#tb 0: ") for line in lines if line.startswith("#tb 0: ")))
    records = [row.split(",") for row in lines if row and not row.startswith("#")]
    assert len(records) == receipt["framesWritten"], decoded
    hashes = []
    for row, frame in zip(records, receipt["frames"], strict=True):
        assert len(row) == 6 and int(row[4]) == receipt["width"] * receipt["height"] * 3, row
        assert int(row[2]) * decoded_clock == frame["outputPts"] * mux_clock, (row, frame)
        digest = row[5].strip()
        assert re.fullmatch(r"[a-f0-9]{64}", digest), row
        hashes.append(digest)
    return hashes


def choose_backend(editor, observe, label, backend):
    click(editor, BACKEND_COMBO)
    click(editor, label)
    expected = {"backend": backend, "device": ""}
    return editor.wait(f"select {label} encoder",
                       lambda: state if (state := observe()) and state["encoderHardware"] == expected else None,
                       timeout=15)


def verify_encoder_export(editor, observe, movie, job, ffmpeg, expected_backend):
    record, receipt = start_export(editor, observe, movie, job)
    hardware = receipt["encodeHardware"]
    assert hardware["backend"] == expected_backend, hardware
    assert record["finished"]["actualEncodeHardware"] == hardware, record
    if expected_backend == "vulkan":
        assert hardware["device"] and 0 < hardware["surfaceLimit"] <= 64, hardware
    else:
        assert hardware["surfaceLimit"] == 0, hardware
    record["encodeHardware"] = hardware
    record["decodedFrameSha256"] = decode_frame_hashes(ffmpeg, movie, receipt)
    return record


def exercise(editor, job_path, job, movie, *, ffmpeg=None):
    def observe():
        return editor.keyboard("wait", frames=3).get("videoExport")

    click(editor, "View menu")
    click(editor, PANEL)
    opened = editor.wait("open the docked Video export panel", observe, timeout=15)
    assert opened["docked"] and opened["available"] and not opened["running"], opened
    loaded = load_settings(editor, observe, job_path, job)

    if ffmpeg is None:
        result, _ = start_export(editor, observe, movie, job)
    else:
        assert loaded["encoderHardware"] is None, loaded
        vulkan = choose_backend(editor, observe, "Vulkan Video", "vulkan")
        result = verify_encoder_export(editor, observe, movie, job, ffmpeg, "vulkan")
        software_movie = movie.with_name("editor-export-software.mp4")
        enter_field(editor, OUTPUT_MP4, software_movie)
        software = choose_backend(editor, observe, "Software", "software")
        software_job = {**job, "output": str(software_movie)}
        software_result = verify_encoder_export(editor, observe, software_movie, software_job, ffmpeg, "software")
        result["processEncodeDefault"] = "software"
        result["encoderSelections"] = {"vulkan": vulkan["encoderHardware"], "software": software["encoderHardware"]}
        result["softwareExport"] = software_result

        fallback_movie = movie.with_name("editor-export-vulkan-fallback.mp4")
        fallback_job = {**job, "output": str(fallback_movie), "encoderBackend": "vulkan", "encoderDevice": 255}
        fallback_path = job_path.with_name("unavailable-vulkan-device-job.json")
        fallback_path.write_text(json.dumps(fallback_job, indent=2) + "\n", encoding="utf-8")
        fallback_settings = load_settings(editor, observe, fallback_path, fallback_job)
        assert fallback_settings["encoderHardware"] == {"backend": "vulkan", "device": "255"}, fallback_settings
        fallback = verify_encoder_export(editor, observe, fallback_movie, fallback_job, ffmpeg, "software")
        reason = fallback["encodeHardware"]["reason"]
        assert "vulkan device 255" in reason.lower() and "could not open the media device" in reason.lower(), fallback
        assert fallback["decodedFrameSha256"] == software_result["decodedFrameSha256"], fallback

        start_button = editor.keyboard("wait", frames=2)["nativeWidgets"]["Start export"]
        scroll_at = [round(coordinate) for coordinate in start_button]
        editor.keyboard("wheel", position=scroll_at, delta=-8)
        drawn_status = editor.wait("visible Encode fallback status",
                                   lambda: (observe() or {}).get("drawnEncodeStatus"), timeout=15)
        assert drawn_status.startswith("Encode  software") and reason in drawn_status, fallback
        result["vulkanDeviceFallback"] = {**fallback, "loaded": fallback_settings, "drawnEncodeStatus": drawn_status}

    screenshot = editor.capture("video-export-complete.png")
    capture_receipt = screenshot.with_suffix(".png.capture.json")
    editor.wait("screen capture receipt", capture_receipt.is_file, timeout=15)
    assert read_json(capture_receipt)["includesUi"], capture_receipt
    if ffmpeg is not None:
        editor.keyboard("wheel", position=scroll_at, delta=8)
        override_path = job_path.with_name("explicit-encoder-job.json")
        override = {**job, "encoderBackend": "vulkan", "encoderDevice": 0}
        override_path.write_text(json.dumps(override, indent=2) + "\n", encoding="utf-8")
        imported = load_settings(editor, observe, override_path, override)
        assert imported["encoderHardware"] == {"backend": "vulkan", "device": "0"}, imported
        result["importedEncoderHardware"] = imported["encoderHardware"]
    return {**result, "job": str(job_path), "loaded": loaded, "screenshot": str(screenshot)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, help="Ninja Release build used to compile the native editor probe.")
    parser.add_argument("--job", type=Path, required=True, help="Existing offline export job used as the settings template.")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--probe-exe", type=Path, help="Reuse an already instrumented native Release editor.")
    parser.add_argument("--verify-hardware-selection", action="store_true",
                        help="Export H.264 using Vulkan Video, software, and unavailable-device fallback in the same editor.")
    parser.add_argument("--ffmpeg", type=Path, help="Independent FFmpeg executable for encoder-selection output checks.")
    args = parser.parse_args()
    if not args.build_dir and not args.probe_exe:
        parser.error("provide --build-dir or --probe-exe")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="video-export-editor-", dir=args.output_dir.resolve()))
    print(f"Native video export editor evidence {work}", flush=True)
    if args.verify_hardware_selection and args.ffmpeg is None:
        parser.error("--verify-hardware-selection requires --ffmpeg")
    ffmpeg = args.ffmpeg.resolve(strict=True) if args.verify_hardware_selection else None
    job_path, job, movie = stage_job(args.job.resolve(strict=True), work, verify_hardware_selection=ffmpeg is not None)
    probe = (args.probe_exe.resolve(strict=True) if args.probe_exe
             else build_probe(args.build_dir.resolve(strict=True), work))
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    if ffmpeg is not None:
        env["CONTAINER_VIDEO_ENCODE"] = "software"
        env.pop("CONTAINER_VIDEO_ENCODE_DEVICE", None)
    options = ["--hidden", "--validation", "--width", "1440", "--height", "1080" if ffmpeg else "1000", "--msaa", "1",
               "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
               "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        result = exercise(editor, job_path, job, movie, ffmpeg=ffmpeg)
        telemetry = editor.work / "video-export-editor.telemetry.json"
        editor.keyboard("telemetry", path=str(telemetry))
        result["build"] = read_json(telemetry)["build"]
        if args.expected_revision:
            assert result["build"]["revision"] == args.expected_revision, result["build"]
        editor.close()
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    if ffmpeg is not None:
        log = (editor.work / "editor.log").read_text(encoding="utf-8", errors="replace")
        assert not re.search(r"Validation Error|VUID-", log), editor.work / "editor.log"
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("Native video export editor smoke passed", flush=True)


if __name__ == "__main__":
    main()

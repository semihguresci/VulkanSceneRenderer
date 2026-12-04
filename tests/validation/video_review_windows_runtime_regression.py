"""Verify exact video frame seek and pixels in the native Windows Video review dock."""

import argparse
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import re
import subprocess
from tempfile import mkdtemp

from PIL import Image

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja, verify_validation
from video_pts_fixtures import probe_media, verify_decoded_chart


PANEL = "Video review"
PATH_FIELD = "Local video path"
SEEK_FIELD = "Seek PTS"

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace video_review_test {
inline nlohmann::json view;
inline nlohmann::json quad;
inline int frame{};
inline int imageFrame{};
}
"""

VIEW_OBSERVATION = r"""
    video_review_test::frame = ImGui::GetFrameCount();
    video_review_test::view = {{"status", statusLabel(view_.status)}, {"error", view_.message},
        {"path", util::pathToUtf8(view_.path.filename())}, {"docked", ImGui::IsWindowDocked()},
        {"pts", view_.currentPts ? nlohmann::json(*view_.currentPts) : nlohmann::json(nullptr)},
        {"requestedPts", view_.requestedPts ? nlohmann::json(*view_.requestedPts) : nlohmann::json(nullptr)},
        {"width", view_.frameWidth}, {"height", view_.frameHeight}, {"rotation", view_.frameRotationDegrees}};
    if (view_.description) {
      const auto& description = *view_.description;
      video_review_test::view["stream"] = {{"container", description.container}, {"codec", description.codec},
          {"colorRange", description.colorRange}, {"colorMatrix", description.colorMatrix},
          {"pixelFormat", description.pixelFormat},
          {"hardwareBackend", video::videoHardwareBackendName(description.hardware.backend)},
          {"timeBase", {{"numerator", description.timeBase.numerator}, {"denominator", description.timeBase.denominator}}}};
    }
"""

IMAGE_OBSERVATION = r"""
  video_review_test::imageFrame = ImGui::GetFrameCount();
  const auto screen = ImGui::GetMainViewport()->Pos;
  video_review_test::quad = nlohmann::json::array();
  for (const auto& point : {rotate(-width / 2, -height / 2), rotate(width / 2, -height / 2),
                            rotate(width / 2, height / 2), rotate(-width / 2, height / 2)})
    video_review_test::quad.push_back({point.x - screen.x, point.y - screen.y});
"""


def build_probe(build, work, *, keyboard_probe=None, gui_probe=None, extra_sources=()):
    ninja = release_ninja(build)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    imgui_config = re.search(r"^imgui_DIR:[^=]+=(.+)$", cache, re.M)
    assert imgui_config, "The release CMake cache does not identify the linked ImGui package"
    imgui_include = Path(imgui_config[1]).resolve(strict=True).parents[1] / "include"

    def docking_headers(code):
        for header in ("imgui.h", "imgui_internal.h", "imgui_stdlib.h", "imgui_impl_glfw.h", "imgui_impl_vulkan.h"):
            code = code.replace(f"#include <{header}>", f'#include "{(imgui_include / header).as_posix()}"')
        return code

    common = work / "video_review_common_observation.h"
    common.write_text(docking_headers(OBSERVATION_HEADER.read_text(encoding="utf-8")), encoding="utf-8")
    observation = work / "video_review_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    references = f'#include "{common.as_posix()}"\n#include "{observation.as_posix()}"'
    probe_header = work / "video_review_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"),
                         '#include "windows_keyboard_review_observation.h"', references)
    probe = replace_once(probe, '      result["frame"] = context->FrameCount;',
                         '      if (video_review_test::frame == context->FrameCount)\n'
                         '        result["video"] = video_review_test::view;\n'
                         '      if (video_review_test::imageFrame == context->FrameCount)\n'
                         '        result["videoQuad"] = video_review_test::quad;\n'
                         '      result["frame"] = context->FrameCount;')
    probe_header.write_text(docking_headers(keyboard_probe(probe) if keyboard_probe else probe), encoding="utf-8")

    app_path = REPO / "src/app/Application.cpp"
    app = replace_once(app_path.read_text(encoding="utf-8"), "#include <dwmapi.h>",
                       f'#include <dwmapi.h>\n#include "{probe_header.as_posix()}"')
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
        ("ImGui::MenuItem(kVideoReviewWindow, nullptr, videoPlayer_.visible())", PANEL),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
    if gui_probe:
        gui = gui_probe(gui)

    player_path = REPO / "src/utility/VideoPlayerControls.cpp"
    player = replace_once(player_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                          "#include <imgui_stdlib.h>\n" + references)
    player = replace_once(player, "  if (ImGui::Begin(kVideoReviewWindow, &opened)) {",
                          "  if (ImGui::Begin(kVideoReviewWindow, &opened)) {\n" + VIEW_OBSERVATION)
    player = replace_once(player, "  ImGui::Dummy({available.x, imageHeight});",
                          "  ImGui::Dummy({available.x, imageHeight});\n" + IMAGE_OBSERVATION)
    for expression, label in (
        ('ImGui::InputTextWithHint("##VideoPath", "Local video path", &pathInput_,\n'
         '                                                   ImGuiInputTextFlags_EnterReturnsTrue)', PATH_FIELD),
        ('ImGui::InputTextWithHint("##VideoSeekPts", "Signed integer", &seekInput_,\n'
         '                                                         ImGuiInputTextFlags_EnterReturnsTrue)', SEEK_FIELD),
        ('ImGui::Button("Next frame")', "Next frame"),
    ):
        player = replace_once(player, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
    play = 'ImGui::Button(view_.status == Status::Playing ? "Pause###VideoPlay" : "Play###VideoPlay")'
    player = replace_once(player, play,
                          'keyboard_review_test::ObserveNativeWidget('
                          f'view_.status == Status::Playing ? "Pause" : "Play", {play})')

    sources = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
        (player_path, player, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/VideoPlayerControls.cpp.obj"),
        *extra_sources,
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, path, docking_headers(code), target)
                                         for path, code, target in sources])


def click(editor, label):
    position = editor.wait(f"visible native widget {label}",
                           lambda: editor.keyboard("wait", frames=2).get("nativeWidgets", {}).get(label),
                           timeout=15)
    editor.keyboard("click", position=[round(coordinate) for coordinate in position])


def toggle_panel(editor):
    click(editor, "View menu")
    click(editor, PANEL)


def enter_text(editor, label, value):
    click(editor, label)
    state = editor.keyboard("wait", frames=2)
    assert state["wantTextInput"] and state["navWindow"] == PANEL, state
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text=str(value))
    editor.keys("Enter")


def current(editor, label, predicate):
    def observe():
        state = editor.keyboard("wait", frames=2)
        return state if "video" in state and predicate(state["video"]) else None

    return editor.wait(label, observe, timeout=20)


def capture_chart(editor, state, quad, manifest, frame, label):
    image_path = editor.capture(f"{label}.png")
    receipt_path = image_path.with_suffix(".png.capture.json")
    editor.wait(f"screenshot receipt for {label}", receipt_path.is_file)
    receipt = json.loads(receipt_path.read_bytes())
    assert receipt["includesUi"], receipt
    with Image.open(image_path) as source:
        image = source.convert("RGB")
    image_scale_x = image.width / state["nativeClientSize"][0]
    image_scale_y = image.height / state["nativeClientSize"][1]
    top_left, top_right, _, bottom_left = quad
    width, height = manifest["width"], manifest["height"]

    def sample(x, y):
        u, v = (x + .5) / width, (y + .5) / height
        screen_x = top_left[0] + (top_right[0] - top_left[0]) * u + (bottom_left[0] - top_left[0]) * v
        screen_y = top_left[1] + (top_right[1] - top_left[1]) * u + (bottom_left[1] - top_left[1]) * v
        coordinate = (round(screen_x * image_scale_x), round(screen_y * image_scale_y))
        return image.getpixel(coordinate)

    counter = sum((sum(sample(cell["x"], cell["y"])) > 3 * 128) << bit
                  for bit, cell in enumerate(manifest["counterCells"]))
    assert counter == frame["frameId"], (label, frame, counter, quad)
    for patch in manifest["palette"]:
        actual = sample(patch["x"], patch["y"])
        assert max(abs(value - expected) for value, expected in zip(actual, patch["rgb"], strict=True)) <= 20, (
            label, patch, actual, quad)
    return {"visibleFrameId": counter, "image": str(image_path)}


def check_pixels(editor, state, manifest, frame, label):
    return {**capture_chart(editor, state, state["videoQuad"], manifest, frame, label), "pts": state["video"]["pts"],
            "rotation": state["video"]["rotation"], "requestedPts": state["video"]["requestedPts"]}


def open_clip(editor, path):
    enter_text(editor, PATH_FIELD, path)


def expect_frame(editor, clip, index, *, requested=None):
    frame = clip["frames"][index]
    state = current(editor, f"presented frame {index} at PTS {frame['pts']}",
                    lambda video: video["path"] == clip["file"] and video["pts"] == frame["pts"] and
                    video["status"] in ("Paused", "End of video"))
    video = state["video"]
    assert video["docked"] and state["videoQuad"], state
    assert video["rotation"] == clip["rotation"], video
    assert video["stream"]["codec"] == "h264" and video["stream"]["timeBase"] == clip["timeBase"], video
    assert video["stream"]["colorRange"] == "tv" and video["stream"]["colorMatrix"] == "bt709", video
    assert video["stream"]["pixelFormat"] == "yuv420p", video
    if requested is not None:
        assert video["requestedPts"] == requested, video
    return state, frame


def exercise(editor, fixtures, manifest):
    footage = manifest["clips"]
    mp4, mkv, rotated = footage["mp4"], footage["mkv"], footage["rotated"]
    toggle_panel(editor)
    open_clip(editor, fixtures / mp4["file"])
    witnesses = []
    for index in (0, 1):
        state, frame = expect_frame(editor, mp4, index)
        witnesses.append(check_pixels(editor, state, manifest, frame, f"initial-step-{index}"))
        if index == 0:
            click(editor, "Next frame")

    for index, request in ((8, mp4["frames"][8]["pts"] + 1), (2, mp4["frames"][3]["pts"] - 1),
                           (0, -500)):
        enter_text(editor, SEEK_FIELD, request)
        state, frame = expect_frame(editor, mp4, index, requested=request)
        witnesses.append(check_pixels(editor, state, manifest, frame, f"seek-{request}"))

    click(editor, "Play")
    current(editor, "video playback drains at end", lambda state: state["status"] == "End of video")
    state, frame = expect_frame(editor, mp4, len(mp4["frames"]) - 1)
    witnesses.append(check_pixels(editor, state, manifest, frame, "complete-playback"))

    open_clip(editor, fixtures / mkv["file"])
    state, frame = expect_frame(editor, mkv, 0)
    assert state["video"]["stream"]["container"] == "matroska", state
    witnesses.append(check_pixels(editor, state, manifest, frame, "matroska"))

    open_clip(editor, fixtures / rotated["file"])
    rotation_request = rotated["frames"][5]["pts"]
    expect_frame(editor, rotated, 0)
    enter_text(editor, SEEK_FIELD, rotation_request)
    state, frame = expect_frame(editor, rotated, 5, requested=rotation_request)
    witnesses.append(check_pixels(editor, state, manifest, frame, "rotated"))

    open_clip(editor, fixtures / "bad.mp4")
    failed = current(editor, "corrupt file is reported locally",
                     lambda video: video["path"] == "bad.mp4" and video["status"] == "Video playback failed")
    assert failed["video"]["error"] and "videoQuad" not in failed, failed
    open_clip(editor, fixtures / mp4["file"])
    state, frame = expect_frame(editor, mp4, 0)
    witnesses.append(check_pixels(editor, state, manifest, frame, "reopened-after-error"))
    toggle_panel(editor)
    assert "video" not in editor.keyboard("wait", frames=4)
    toggle_panel(editor)
    reopened = current(editor, "closed video released its active frame",
                       lambda video: video["status"] == "Open a local recording to begin.")
    assert "videoQuad" not in reopened and reopened["video"]["pts"] is None, reopened
    return {"videoFrames": witnesses, "corruptInputError": failed["video"]["error"], "releasedOnClose": True}


def make_aspect_clips(work, fixtures, manifest, ffmpeg, ffprobe):
    source = fixtures / manifest["clips"]["mp4"]["file"]
    square_display = Fraction(manifest["width"], manifest["height"])

    def run(executable, *args):
        return subprocess.run([str(executable), *map(str, args)], check=True, timeout=30, stdout=subprocess.PIPE).stdout

    def inspect(path):
        return json.loads(run(ffprobe, "-v", "error", "-select_streams", "v:0", "-show_packets", "-show_streams",
                              "-show_data_hash", "sha256", "-show_entries",
                              "stream=width,height,time_base,sample_aspect_ratio,display_aspect_ratio,extradata_hash:"
                              "stream_side_data=rotation:packet=pts,duration,data_hash", "-of", "json", path))

    def ratio(value, default):
        return Fraction(value.replace(":", "/")) if value and value != "N/A" else default

    original = inspect(source)
    original_stream, = original["streams"]
    clips = {}
    for label, sar, rotation in (("square", Fraction(1), 0), ("anamorphic", Fraction(4, 3), 0),
                                 ("anamorphic-rotated", Fraction(4, 3), 90)):
        output = work / f"{label}.mp4"
        dar = square_display * sar
        run(ffmpeg, "-nostdin", "-v", "error", "-copyts", "-display_rotation", rotation, "-i", source,
            "-map", "0:v:0", "-c:v", "copy", "-aspect", f"{dar.numerator}:{dar.denominator}",
            "-video_track_timescale", manifest["clips"]["mp4"]["timeBase"]["denominator"],
            "-avoid_negative_ts", "disabled", output)
        evidence = inspect(output)
        stream, = evidence["streams"]
        for field in ("width", "height", "time_base", "extradata_hash"):
            assert stream[field] == original_stream[field], (field, stream, original_stream)
        assert evidence["packets"] == original["packets"], (label, evidence["packets"], original["packets"])
        assert ratio(stream.get("sample_aspect_ratio"), Fraction(1)) == sar, stream
        assert ratio(stream.get("display_aspect_ratio"), square_display) == dar, stream
        clip = probe_media(ffprobe, output)
        assert clip["rotation"] == rotation, clip
        verify_decoded_chart(ffmpeg, output)
        clips[label] = (clip, float(dar), evidence)
    return clips


def measured_aspect(quad):
    x, y = zip(*quad, strict=True)
    return (math.dist(quad[0], quad[1]) / math.dist(quad[0], quad[3]),
            (max(x) - min(x)) / (max(y) - min(y)))


def exercise_aspect(editor, work, manifest, clips, expected_backend):
    toggle_panel(editor)
    cases, failures = {}, []
    for label, (clip, dar, independent) in clips.items():
        open_clip(editor, work / clip["file"])
        expect_frame(editor, clip, 0)
        index = 5
        requested = clip["frames"][index]["pts"]
        enter_text(editor, SEEK_FIELD, requested)
        state, frame = expect_frame(editor, clip, index, requested=requested)
        assert (state["video"]["width"], state["video"]["height"]) == (manifest["width"], manifest["height"]), state
        backend = state["video"]["stream"].get("hardwareBackend")
        if expected_backend and backend != expected_backend:
            failures.append(f"{label}: expected the {expected_backend} decoder, observed {backend!r}")
        pixels = check_pixels(editor, state, manifest, frame, label)
        quad = state["videoQuad"]
        edges, bounds = measured_aspect(quad)
        expected_bounds = 1 / dar if clip["rotation"] == 90 else dar
        if not math.isclose(edges, dar, rel_tol=.008) or not math.isclose(bounds, expected_bounds, rel_tol=.008):
            failures.append(f"{label}: quad edge and bounding-box ratios {edges:.4f}, {bounds:.4f}; "
                            f"expected {dar:.4f}, {expected_bounds:.4f}")
        cases[label] = {"input": independent, "backend": backend, "quad": quad, "codedWidth": manifest["width"],
                        "codedHeight": manifest["height"], "edgeAspect": edges, "boundsAspect": bounds,
                        "expectedEdgeAspect": dar, "expectedBoundsAspect": expected_bounds, **pixels}
    return {"aspectCases": cases, "failures": failures}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--fixtures", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--ffmpeg-bin", type=Path, help="Prepend the directory containing the optional runtime DLLs.")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private test executable.")
    parser.add_argument("--expected-revision", help="Require the native renderer to report this source revision.")
    parser.add_argument("--verify-aspect", action="store_true", help="Run the matched square and anamorphic H.264 playback cases.")
    parser.add_argument("--ffmpeg", type=Path, help="FFmpeg executable for the anamorphic fixtures.")
    parser.add_argument("--ffprobe", type=Path, help="FFprobe executable for independent aspect and timestamp checks.")
    parser.add_argument("--aspect-decoder", choices=("software", "vulkan"), help="Require this decoder for the aspect playback.")
    args = parser.parse_args()
    if args.verify_aspect and not (args.ffmpeg and args.ffprobe):
        parser.error("--verify-aspect requires --ffmpeg and --ffprobe")
    if args.aspect_decoder and not args.verify_aspect:
        parser.error("--aspect-decoder requires --verify-aspect")
    build = args.build_dir.resolve(strict=True)
    fixtures = args.fixtures.resolve(strict=True)
    manifest = json.loads((fixtures / "manifest.json").read_bytes())
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="video-review-native-", dir=args.output_dir.resolve()))
    print(f"Native video review evidence {work}", flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    clips = (make_aspect_clips(work, fixtures, manifest, args.ffmpeg.resolve(strict=True), args.ffprobe.resolve(strict=True))
             if args.verify_aspect else None)
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    if args.ffmpeg_bin:
        env["PATH"] = str(args.ffmpeg_bin.resolve(strict=True)) + os.pathsep + env["PATH"]
    if args.aspect_decoder:
        env["CONTAINER_VIDEO_DECODE"] = args.aspect_decoder
        env.pop("CONTAINER_VIDEO_DECODE_DEVICE", None)
    options = ["--hidden", "--validation", "--width", "1440", "--height", "1000", "--msaa", "1",
               "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
               "--editor-layout", str(work / "editor-layout.ini"),
               "--model", str(REPO / "models/validation/cornell_box_local_light.gltf")]
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        result = (exercise_aspect(editor, work, manifest, clips, args.aspect_decoder)
                  if clips else exercise(editor, fixtures, manifest))
        telemetry = editor.work / "video-build.telemetry.json"
        editor.keyboard("telemetry", path=str(telemetry))
        result["build"] = json.loads(telemetry.read_bytes())["build"]
        if args.expected_revision:
            assert result["build"]["revision"] == args.expected_revision, result["build"]
        editor.close()
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if result.get("failures"):
        raise AssertionError("\n".join(result["failures"]))
    print("Video review native Windows runtime regression passed", flush=True)


if __name__ == "__main__":
    main()

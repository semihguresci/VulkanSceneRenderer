#!/usr/bin/env python3
"""Verify the docked editor shell through real X11 input on an isolated display."""

import argparse
import errno
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
from tempfile import mkdtemp
import time

from PIL import Image

from display_capture_test_support import validation_log_error
from scene_linear_capture_x11 import X11Desktop, require


ROOT = Path(__file__).resolve().parents[2]
HEADER = Path(__file__).with_name("docked_editor_shell_x11_probe.h")

RENDERER_OBSERVATION = r"""
  const auto publishEditorShell = [&] { editor_shell_probe::snapshot([&] {
    VkPhysicalDeviceProperties gpu{};
    vkGetPhysicalDeviceProperties(svc_.ctx.deviceWrapper->physicalDevice(), &gpu);
    const auto extent = svc_.swapChainManager.extent();
    VmaTotalStatistics allocations{};
    vmaCalculateStatistics(svc_.allocationManager.memoryManager()->allocator(), &allocations);
    int width{}, height{};
    glfwGetWindowSize(svc_.nativeWindow, &width, &height);
    nlohmann::json info{
        {"build", rendererBuildMetadata()}, {"gpu", gpu.deviceName}, {"nativeClient", {width, height}},
        {"validationEnabled", svc_.config.enableValidationLayers}, {"resolution", {extent.width, extent.height}},
        {"guiPipelineGeneration", gui.swapchainRenderingGeneration()}, {"submittedFrames", frame_.submittedFrameCount},
        {"graphIdentity", sceneGraph_.identity()}, {"selectedPath", nlohmann::json::array()},
        {"sceneEditHistory", {{"undo", sceneEdits_ ? sceneEdits_->undoCount() : 0},
                              {"redo", sceneEdits_ ? sceneEdits_->redoCount() : 0}}},
        {"gui", {{"status", gui.statusMessage()}, {"modelLoading", {{"pending", modelLoadPending()}}}}},
        {"shaderReload", {{"vmaBytes", allocations.total.statistics.allocationBytes},
                          {"vmaAllocations", allocations.total.statistics.allocationCount}}},
        {"cpuFrameTimesMs", nlohmann::json::array()}};
    if (subs_.rendererTelemetry) {
      constexpr auto phase = static_cast<std::size_t>(RendererTelemetryPhase::Frame);
      for (const auto& frame : subs_.rendererTelemetry->view().history)
        info["cpuFrameTimesMs"].push_back(frame.cpuPhasesMs[phase]);
    }
    auto current = sceneState_.selectedMeshNode;
    for (unsigned depth = 0; depth < 32; ++depth) {
      const auto* node = sceneGraph_.getNode(current);
      if (!node) break;
      info["selectedPath"].push_back({{"id", current}, {"name", node->name}, {"sourceNode", node->sourceNodeIndex}});
      current = node->parent;
    }
    return info;
  }); };
"""

VIDEO_OBSERVATION = r"""
  if (std::getenv("CONTAINER_EDITOR_SHELL_PROBE")) {
    auto& observed = editor_shell_probe::video;
    observed = {{"visible", visible}, {"surfaces", 0}, {"bytes", 0}};
    if (videoReview_) {
      VkDeviceSize bytes{};
      uint64_t uploaded{};
      size_t count{};
      for (const auto& slot : videoReview_->slots) {
        if (!slot) continue;
        bytes += slot->allocationBytes;
        if (uploaded < slot->uploadedSerial) uploaded = slot->uploadedSerial;
        ++count;
      }
      observed["surfaces"] = count;
      observed["bytes"] = bytes;
      observed["uploadedSerial"] = uploaded;
      const auto sample = videoReview_->playback.snapshot();
      observed["cpuFrame"] = bool(sample.frame);
      if (sample.frame) {
        observed["pts"] = sample.frame->pts;
        observed["frameSerial"] = sample.frameSerial;
      }
      if (sample.description) {
        const auto base = sample.description->timeBase;
        observed["timeBase"] = {base.numerator, base.denominator};
      }
      observed["paused"] = sample.status == video::PlaybackStatus::Paused;
    }
  }
"""

VIDEO_TEXTURE = r"""
  editor_shell_probe::videoImageFrame = ImGui::GetFrameCount();
  editor_shell_probe::videoImageMin = rotate(-width / 2, -height / 2);
  editor_shell_probe::videoImageMax = rotate(width / 2, height / 2);
  const auto shellClip = ImGui::GetCurrentWindowRead()->ClipRect;
  editor_shell_probe::videoClipMin = shellClip.Min;
  editor_shell_probe::videoClipMax = shellClip.Max;
"""


def insert_after(source, anchor, text):
    require(source.count(anchor) == 1, f"Native test anchor is missing or ambiguous: {anchor!r}")
    return source.replace(anchor, anchor + "\n" + text)


def widgets(source, entries):
    for method, argument in entries:
        anchor = f"ImGui::{method}({argument}"
        require(anchor in source, f"Native widget anchor is missing: {anchor}")
        source = source.replace(anchor, f"editor_shell_probe::{method}({argument}")
    return source


def instrumented_sources():
    gui = ROOT / "src/utility/GuiManager.cpp"
    player = ROOT / "src/utility/VideoPlayerControls.cpp"
    video = ROOT / "src/renderer/core/RendererFrontendVideoReview.cpp"
    include = f'#include "{HEADER.as_posix()}"\n'
    gui_code = widgets(gui.read_text(encoding="utf-8"), (
        ("BeginMenu", '"View"'), ("MenuItem", "kVideoReviewWindow"),
        ("MenuItem", '"Dock Video below Scene Controls"'), ("MenuItem", '"Scene hierarchy"'),
        ("TreeNode", '"Scene Hierarchy"'), ("Button", '"Add empty node"'),
        ("InputText", '"##SceneHierarchyRename"'),
        ("InputTextWithHint", '"##OpenModelPath"'), ("InputText", '"##ImageExportPath"'),
        ("Button", '"Window PNG"'), ("Button", '"Viewport PNG"'),
    ))
    focus = 'ImGui::SmallButton("Focus##SceneHierarchyFocus")'
    require(gui_code.count(focus) == 1, "The native inspector focus button changed")
    tree = "  if (row.hasChildren && open != row.expanded)"
    require(gui_code.count(tree) == 1, "The native scene hierarchy disclosure anchor changed")
    gui_code = gui_code.replace(tree,
        '  if (row.hasChildren) editor_shell_probe::treeArrow(std::string("Expand ") + node->name);\n' + tree)
    yield gui, include + gui_code.replace(focus,
        f'editor_shell_probe::observe((std::string("Focus ") + node->name).c_str(), {focus})')
    yield player, include + widgets(insert_after(player.read_text(encoding="utf-8"),
                                                 "  ImGui::Dummy({available.x, imageHeight});", VIDEO_TEXTURE), (
         ("InputTextWithHint", '"##VideoPath"'), ("InputTextWithHint", '"##VideoSeekPts"'),
         ("Button", '"Next frame"'),
    ))
    code = insert_after(video.read_text(encoding="utf-8"), "#include <imgui_impl_vulkan.h>",
                        '#ifndef GLFW_INCLUDE_NONE\n#define GLFW_INCLUDE_NONE\n#endif\n#include <GLFW/glfw3.h>\n'
                        '#include "Container/renderer/core/RendererBuildMetadata.h"\n'
                        '#include "Container/renderer/core/RendererTelemetry.h"\n'
                        '#include "Container/utility/SceneEditHistory.h"')
    code = insert_after(code, "  const bool visible = gui.videoPlayerVisible();", RENDERER_OBSERVATION)
    code = insert_after(code, "  gui.drawVideoPlayer();", "  publishEditorShell();")
    anchor = "  if (!visible) return;"
    require(code.count(anchor) == 1, "Local video observation anchor changed")
    yield video, include + code.replace(anchor, VIDEO_OBSERVATION + "  if (!visible) { publishEditorShell(); return; }")


def build_probe(build, work, source_builder=instrumented_sources):
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    ninja = re.search(r"^CMAKE_MAKE_PROGRAM:FILEPATH=(.+)$", cache, re.M)[1].strip()
    database = json.loads(subprocess.check_output([ninja, "-t", "compdb", "-x"], cwd=build, text=True))
    sources = {Path(row["directory"], row["file"]).resolve(): row for row in database if "file" in row}
    objects = []
    for source, code in source_builder():
        row = sources[source]
        copy, obj = work / source.name, work / (source.name + ".o")
        copy.write_text(code, encoding="utf-8")
        original = iter(shlex.split(row["command"]))
        command = []
        for argument in original:
            if argument in ("-MD", "-MMD", "-MP"):
                continue
            if argument in ("-MT", "-MQ", "-MF"):
                next(original)
                continue
            if argument == "-o":
                next(original)
                command.extend(("-o", str(obj)))
            elif argument.endswith(source.name) and Path(row["directory"], argument).resolve() == source:
                command.extend(("-I" + str(source.parent), str(copy)))
            else:
                command.append(argument)
        require(str(copy) in command and str(obj) in command, f"Cannot isolate compile command for {source}")
        subprocess.run(command, cwd=row["directory"], check=True, timeout=600)
        objects.append(str(obj))
    link = next(row for row in database if row.get("output") == "VulkanSceneRenderer")
    command = shlex.split(link["command"])
    if command[:2] == [":", "&&"]:
        command = command[2:]
    if "&&" in command:
        command = command[:command.index("&&")]
    output = build / f"VulkanSceneRenderer-{work.name}"
    command[command.index("-o") + 1] = str(output)
    # Explicit objects satisfy the same symbols before the corresponding
    # original objects can be pulled from the normal static libraries.
    command[1:1] = objects
    subprocess.run(command, cwd=link["directory"], check=True, timeout=600)
    return output


def atomic_text(path, text):
    temporary = path.with_suffix(".tmp")
    temporary.write_text(text, encoding="utf-8")
    temporary.replace(path)


class Editor:
    def __init__(self, desktop, executable, folder, layout, model, fixture, environment, timeout, *, scene_arguments=None):
        self.desktop, self.folder, self.timeout = desktop, folder, timeout
        self.serial = 0
        self.window = None
        folder.mkdir()
        width, height = fixture["windowSize"]
        log_settings = folder / "vk_layer_settings.txt"
        log_settings.write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
        self.log_path = folder / "editor.log"
        config = {**environment, "CONTAINER_EDITOR_SHELL_PROBE": str(folder),
                  "VK_LAYER_SETTINGS_PATH": str(folder), "VK_LOADER_DEBUG": "layer",
                  "VK_LOADER_LAYERS_DISABLE": "~implicit~", "XDG_SESSION_TYPE": "x11"}
        command = [str(executable), "--validation", "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi",
                   "--no-ray-query", "--no-native-ray-cache", "--render-technique", "deferred-raster",
                   "--width", str(width), "--height", str(height), "--editor-layout", str(layout)]
        command.extend(scene_arguments if scene_arguments is not None else [
            "--model", str(model), "--camera-position", *map(str, fixture["cameraPosition"]),
            "--camera-target", "0", "0", "0", "--camera-fov", "43"])
        with self.log_path.open("wb") as stream:
            self.process = subprocess.Popen(command, cwd=folder, env=config, stdout=stream, stderr=subprocess.STDOUT)

    def wait(self, label, check, *, timeout=None):
        deadline = time.monotonic() + (self.timeout if timeout is None else timeout)
        while time.monotonic() < deadline:
            status = self.process.poll()
            require(status is None, f"Editor exited ({status}) before {label}; see {self.log_path}")
            result = check()
            if result:
                return result
            time.sleep(.04)
        raise TimeoutError(f"Timed out waiting for {label}; see {self.folder / 'snapshot.json'} and {self.log_path}")

    def ready(self):
        def find_viewable():
            window = self.desktop.find(self.process.pid)
            return window if window and self.desktop._rect(window)[1] else None

        self.window = self.wait("viewable native X11 editor window", find_viewable)
        self.xdo("windowmove", self.window, 12, 12)
        self.xdo("windowfocus", "--sync", self.window)

    def xdo(self, *args):
        subprocess.run(["xdotool", *map(str, args)], check=True, timeout=self.timeout)

    def state(self):
        self.serial += 1
        serial = self.serial
        atomic_text(self.folder / "observe", f"{serial}\n")
        snapshot = self.folder / "snapshot.json"

        def read():
            try:
                state = json.loads(snapshot.read_text(encoding="utf-8"))
            except OSError as error:
                if error.errno in (errno.ENOENT, errno.ENODATA):
                    return None
                raise
            if state["serial"] == serial:
                return state
            return None

        return self.wait("passive native snapshot", read)

    def observe(self, label, predicate, *, timeout=None):
        def match():
            state = self.state()
            return state if predicate(state) else None
        return self.wait(label, match, timeout=timeout)

    def click(self, point):
        x, y = map(round, point)
        self.xdo("mousemove", "--window", self.window, x, y, "click", 1)

    def hover(self, point):
        x, y = map(round, point)
        self.xdo("mousemove", "--window", self.window, x, y)

    def click_widget(self, point):
        self.hover(point)
        self.state()
        self.click(point)

    def widget(self, name):
        state = self.observe(name, lambda state: name in state["widgets"])
        self.click_widget(state["widgets"][name])

    def key(self, key):
        # A software Vulkan frame can take longer than a fixed keyboard delay.
        # Keep the key down until the native loop has observed another frame.
        before = self.state()["submittedFrames"]
        self.xdo("keydown", key)
        try:
            self.observe(f"native key {key}", lambda row: row["submittedFrames"] > before)
        finally:
            self.xdo("keyup", key)

    def text(self, value):
        self.key("ctrl+a")
        self.xdo("type", "--clearmodifiers", "--delay", "2", str(value))

    def menu(self, label):
        self.widget("View")
        self.widget(label)

    def scroll_video(self, state, *, up):
        panel = state["videoReview"]
        require(panel and panel["visible"], "Video review must be visible to scroll its controls")
        x, y = [round(origin + span / 2) for origin, span in zip(panel["position"], panel["size"], strict=True)]
        self.xdo("mousemove", "--window", self.window, x, y, "click", 4 if up else 5)

    def video_widget(self, name, *, up=False):
        def find():
            state = self.state()
            point = state["widgets"].get(name)
            clip = state["video"].get("clip")
            if point and (not clip or all(lo < coordinate < hi
                                         for lo, coordinate, hi in zip(clip[0], point, clip[1], strict=True))):
                return point
            self.scroll_video(state, up=up)
            return None
        self.click_widget(self.wait(f"visible Video review control {name}", find))

    def resize(self, width, height):
        self.xdo("windowsize", self.window, width, height)
        return self.observe(f"Vulkan drawable {width}x{height}", lambda state:
                            state["nativeClient"] == [width, height] and state["resolution"] == [width, height])

    def close(self):
        self.desktop.finish(self.window)
        require(self.process.wait(timeout=self.timeout) == 0, f"Editor close failed: {self.log_path}")
        log = self.log_path.read_text(encoding="utf-8", errors="replace")
        require('Insert instance layer "VK_LAYER_KHRONOS_validation"' in log and not validation_log_error(log),
                f"Native Vulkan validation failed or was not enabled: {self.log_path}")

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=10)


def has_selection(state, source, name):
    return any(row["name"] == name and row["sourceNode"] == source for row in state["selectedPath"])


def editor_pair(state):
    scene, video = state["sceneControls"], state["videoReview"]
    if not scene or not video or not scene["visible"] or not video["visible"]:
        return False
    before_y = scene["position"][1] + scene["size"][1]
    return (scene["dockId"] and video["dockId"] and scene["dockId"] != video["dockId"]
            and abs(scene["position"][0] - video["position"][0]) < 4
            and abs(before_y - video["position"][1]) < 6
            and state.get("central") and state["central"]["position"][0] < scene["position"][0])


def resource_timing(state):
    times = sorted(time for time in state["cpuFrameTimesMs"] if time > 0)
    require(times, "The renderer did not report meaningful CPU frame measurements")
    resources = state["shaderReload"]
    return {"sampleCount": len(times), "averageCpuFrameMs": sum(times) / len(times),
            "p95CpuFrameMs": times[math.ceil(.95 * len(times)) - 1],
            "vmaBytes": resources["vmaBytes"], "vmaAllocations": resources["vmaAllocations"],
            "previewBytes": state["video"]["bytes"], "framebuffer": state["resolution"]}


def pick_badge(editor, point, name, source, *, timeout=None):
    editor.click(point)
    return editor.observe(f"native viewport pick of {name}", lambda row: has_selection(row, source, name),
                          timeout=timeout)


def video_at(state, pts):
    video = state["video"]
    return (video.get("pts") == pts and video.get("paused") and video.get("timeBase") == [1, 1000]
            and video.get("bytes", 0) > 0 and video.get("image"))


def video_fits(state):
    (left, top), (right, bottom) = state["video"]["image"]
    (min_x, min_y), (max_x, max_y) = state["video"]["clip"]
    return left >= min_x - 1 and right <= max_x + 1 and top >= min_y - 1 and bottom <= max_y + 1


def open_recording(editor, clip, start_pts):
    editor.video_widget("##VideoPath", up=True)
    editor.text(clip)
    editor.key("Return")
    return editor.observe(f"recorded frame at PTS {start_pts}", lambda row: video_at(row, start_pts))


def seek_recording(editor, pts):
    editor.video_widget("##VideoSeekPts")
    editor.text(pts)
    editor.key("Return")
    return editor.observe(f"seek to recorded PTS {pts}", lambda row: video_at(row, pts))


def visible_video(editor, pts):
    def find():
        state = editor.state()
        if not video_at(state, pts):
            return None
        if video_fits(state):
            return state
        top = state["video"]["image"][0][1]
        min_y = state["video"]["clip"][0][1]
        editor.scroll_video(state, up=top < min_y)
        return None
    return editor.wait(f"video PTS {pts} fully inside its native pane", find)


def screenshot(editor, work, name, ui):
    stem = work / name
    editor.key("Escape")
    editor.key("ctrl+shift+e")
    editor.widget("##ImageExportPath")
    editor.text(stem)
    editor.widget("Window PNG" if ui else "Viewport PNG")
    output = Path(str(stem) + ("-window.png" if ui else "-viewport.png"))
    sidecar = Path(str(output) + ".capture.json")
    editor.wait(f"native PNG and sidecar {output.name}", lambda: output.is_file() and sidecar.is_file())
    receipt = json.loads(sidecar.read_text(encoding="utf-8"))
    require(receipt["includesUi"] is ui and receipt["source"] == ("window" if ui else "viewport"),
            f"Native PNG export scope is wrong for {output}")
    return output


BADGE_COLORS = {
    "cyan": lambda r, g, b: b >= 100 and b > g + 16 and g > r + 26,
    "amber": lambda r, g, b: r >= 110 and r > g + 25 and g > b + 22,
    "magenta": lambda r, g, b: r >= 85 and b >= 85 and r > g + 35 and b > g + 35,
}


def badge_centroid(path, state, color):
    with Image.open(path) as source:
        image = source.convert("RGB")
    sx, sy = [image.size[i] / state["nativeClient"][i] for i in range(2)]
    x, y = state["central"]["position"]
    width, height = state["central"]["size"]
    left, top, right, bottom = round(x * sx), round(y * sy), round((x + width) * sx), round((y + height) * sy)
    cropped = image.crop((left, top, right, bottom))
    matches_color = BADGE_COLORS[color]
    pixels = getattr(cropped, "get_flattened_data", cropped.getdata)()
    matches = [index for index, rgb in enumerate(pixels) if matches_color(*rgb)]
    require(len(matches) > 200, f"The actual Vulkan viewport did not render the {color} occurrence: {path}")
    center_x = round(left + sum(index % cropped.width for index in matches) / len(matches))
    center_y = round(top + sum(index // cropped.width for index in matches) / len(matches))
    require(matches_color(*image.getpixel((center_x, center_y))), f"{color} centroid missed its own rendered geometry")
    return [round(center_x / sx), round(center_y / sy)]


def scene_pixels(window_path, viewport_path, state):
    center_x, center_y = badge_centroid(viewport_path, state, "amber")
    with Image.open(window_path) as source:
        window = source.convert("RGB")
    with Image.open(viewport_path) as source:
        viewport = source.convert("RGB")
    require(window.size == viewport.size, "The two capture scopes changed the native capture extent")
    sx, sy = [viewport.size[i] / state["nativeClient"][i] for i in range(2)]
    samples = []
    for dx, dy in ((0, 0), (-35, 18), (30, 42)):
        pixel = (round((center_x + dx) * sx), round((center_y + dy) * sy))
        expected = viewport.getpixel(pixel)
        actual = window.getpixel(pixel)
        require(BADGE_COLORS["amber"](*expected) and actual == expected,
                f"Scene capture scopes disagree at {pixel}: viewport {expected}, window {actual}")
        samples.append({"pixel": pixel, "rgb": actual})
    return samples


def frame_pixels(path, state, fixture, frame_id, *, includes_ui=True):
    with Image.open(path) as source:
        image = source.convert("RGB")
    width, height = state["nativeClient"]
    sx, sy = image.width / width, image.height / height
    (x0, y0), (x1, y1) = state["video"]["image"]
    require(x1 > x0 and y1 > y0, "Video quad bounds are unavailable")
    video = fixture["videoFixture"]

    def sample(x, y):
        x = round((x0 + (x1 - x0) * (x + .5) / video["width"]) * sx)
        y = round((y0 + (y1 - y0) * (y + .5) / video["height"]) * sy)
        return image.getpixel((x, y))

    counter = sum((sum(sample(cell["x"], cell["y"])) > 384) << bit
                  for bit, cell in enumerate(video["counterCells"]))
    palette = [sample(cell["x"], cell["y"]) for cell in video["palette"]]
    worst = max(abs(actual - expected) for cell, rgb in zip(video["palette"], palette, strict=True)
                for actual, expected in zip(rgb, cell["rgb"], strict=True))
    if includes_ui:
        require(counter == frame_id and worst <= 24, f"Video frame pixels at {path}: counter {counter}, RGB delta {worst}")
    else:
        for cell, rgb in zip(video["palette"][:3], palette[:3], strict=True):
            require(max(abs(actual - expected) for actual, expected in zip(rgb, cell["rgb"], strict=True)) > 30,
                    f"A video color patch leaked into the viewport-only PNG {path}")
    return {"path": str(path), "frameCounter": counter, "maxRgbDelta": worst, "samples": palette}


def exercise(editor, fixture, paths, work):
    initial_name, replacement_name = fixture["initialName"], fixture["replacementName"]
    source = fixture["sourceNode"]
    editor.ready()
    initial = editor.observe("native editor is ready", lambda state:
                             state["submittedFrames"] >= 3 and (state["sceneControls"] or {}).get("visible")
                             and (state["statusBar"] or {}).get("visible"))
    editor.menu("Video review")
    editor.menu("Dock Video below Scene Controls")
    docked = editor.observe("separate docked inspector and video beside viewport", editor_pair)
    first = fixture["videoFixture"]["clips"]["mp4"]["startPts"]
    open_recording(editor, paths["video"], first)
    editor.observe("opening a recording shows the full preview without scrolling", lambda row:
                   video_at(row, first) and video_fits(row))
    frame = fixture["seekFrame"]
    frames = fixture["videoFixture"]["clips"]["mp4"]["frames"]
    seek_recording(editor, frames[frame]["pts"])
    selected_video = visible_video(editor, frames[frame]["pts"])
    print(f"Adjacent docks show the paused video at PTS {frames[frame]['pts']}", flush=True)
    initial_png = screenshot(editor, work, "initial-center", False)
    initial_center = badge_centroid(initial_png, selected_video, "cyan")
    control_center = badge_centroid(initial_png, selected_video, "magenta")
    picked = pick_badge(editor, initial_center, initial_name, source)
    require(editor_pair(picked) and video_at(picked, frames[frame]["pts"]),
            "The native viewport pick disturbed its adjacent video dock")
    (x0, y0), (x1, y1) = picked["video"]["image"]
    video_center = [(x0 + x1) / 2, (y0 + y1) / 2]
    editor.hover(control_center)
    editor.observe("passive viewport hover", lambda row: not row["wantCaptureMouse"])
    editor.click(video_center)
    inside_video = editor.observe("video dock owns the crossing click", lambda row: row["wantCaptureMouse"])
    require(inside_video["selectedPath"] == picked["selectedPath"], "Video click changed viewport selection")
    # Give ImGui frames to consume the preceding release before the next
    # motion/button batch, with the pointer still in the video dock.
    editor.observe("previous video click has completed", lambda row:
                   row["wantCaptureMouse"] and row["submittedFrames"] >= inside_video["submittedFrames"] + 2)
    same_poll_crossing = True
    try:
        picked_control = pick_badge(editor, control_center, fixture["controlName"], fixture["controlNode"], timeout=8)
    except TimeoutError:
        same_poll_crossing = False
        editor.hover(control_center)
        editor.observe("control occurrence is under the native viewport pointer", lambda row: not row["wantCaptureMouse"])
        picked_control = pick_badge(editor, control_center, fixture["controlName"], fixture["controlNode"])
    print(f"Native viewport crossing picked {fixture['controlName']}; same input batch: {same_poll_crossing}", flush=True)
    require(picked_control["graphIdentity"] == picked["graphIdentity"], "Video-to-viewport click changed the scene graph")
    pick_badge(editor, initial_center, initial_name, source)
    editor.video_widget("Next frame")
    advanced = editor.observe("video advanced while viewport selection stayed fixed", lambda row:
                              video_at(row, frames[frame + 1]["pts"]) and has_selection(row, source, initial_name))
    editor.menu("Scene hierarchy")
    tree_row = f"Expand {initial_name}"
    hierarchy = editor.observe("native hierarchy shows fixture or its parent", lambda row:
                               tree_row in row["widgets"] or "Expand Scene Root" in row["widgets"])
    if tree_row not in hierarchy["widgets"]:
        editor.widget("Expand Scene Root")
    hierarchy = editor.observe("authored scene hierarchy row is visible", lambda row: tree_row in row["widgets"])
    arrow_x, label_y = hierarchy["widgets"][tree_row]
    # SpanFullWidth includes the outer tree padding. The fixture name sits
    # deeper inside the node column, beyond the disclosure hit region.
    editor.click_widget((arrow_x + 90 * hierarchy["styleDpiScale"], label_y))
    focused = editor.observe("native hierarchy selected the authored row", lambda row:
                            row["selectedPath"] and row["selectedPath"][0]["sourceNode"] == source
                            and row["selectedPath"][0]["name"] == initial_name)
    editor.key("F2")
    editor.observe("F2 focuses the native inline name control", lambda row:
                   "##SceneHierarchyRename" in row["widgets"] and row["wantTextInput"])
    editor.key("ctrl+o")
    typing = editor.state()
    require(typing["wantTextInput"] and "##OpenModelPath" not in typing["widgets"],
            "The global Open Model shortcut captured a focused name edit")
    editor.text(fixture["editedName"])
    editor.key("Return")
    edited = editor.observe("inline rename created a native undo entry", lambda row:
                            has_selection(row, source, fixture["editedName"]) and row["sceneEditHistory"]["undo"] > 0)
    editor.key("ctrl+z")
    undone = editor.observe("Ctrl+Z restored original occurrence name", lambda row:
                            has_selection(row, source, initial_name) and row["sceneEditHistory"]["redo"] > 0)
    print("Native inline rename and Ctrl+Z restored the selected occurrence", flush=True)

    resized = []
    for dimensions in fixture["resizes"]:
        resize_start = time.monotonic()
        editor.resize(*dimensions)
        state = editor.observe("resized dock and video are ready", lambda row:
                               row["nativeClient"] == dimensions and editor_pair(row) and video_at(row, frames[frame + 1]["pts"]))
        resized.append({"elapsedSeconds": time.monotonic() - resize_start, **resource_timing(state),
                        **{key: state[key] for key in ("nativeClient", "guiPipelineGeneration", "sceneControls", "videoReview")}})
    editor.key("ctrl+o")
    editor.widget("##OpenModelPath")
    editor.text(paths["replacementModel"])
    editor.key("Return")
    replaced = editor.observe("native Ctrl+O installed the new model", lambda row:
                              row["graphIdentity"] != initial["graphIdentity"] and not row["gui"]["modelLoading"]["pending"])
    replacement_png = screenshot(editor, work, "replacement-center", False)
    replacement_center = badge_centroid(replacement_png, editor.state(), "amber")
    picked_b = pick_badge(editor, replacement_center, replacement_name, source)
    require(video_at(picked_b, frames[frame + 1]["pts"]), "Model replacement disturbed recorded video")

    shown = visible_video(editor, frames[frame + 1]["pts"])
    window_path = screenshot(editor, work, "editor-window", True)
    viewport_path = screenshot(editor, work, "editor-viewport", False)
    captures = {
        "window": frame_pixels(window_path, shown, fixture, frame + 1),
        "viewport": frame_pixels(viewport_path, shown, fixture, frame + 1, includes_ui=False),
        "sceneInterior": scene_pixels(window_path, viewport_path, shown),
    }
    print("Native resize, replacement pick and both capture scopes verified", flush=True)

    editor.menu("Video review")
    released = editor.observe("closing Video review retired all preview resources", lambda row:
                              not row["video"]["visible"] and not row["video"]["surfaces"] and not row["video"]["bytes"]
                              and not row["video"].get("cpuFrame"))
    editor.menu("Video review")
    editor.observe("reopened Video review has no previous frame", lambda row:
                   row["video"]["visible"] and not row["video"]["bytes"] and not row["video"].get("cpuFrame"))
    reopened = open_recording(editor, paths["video"], first)
    reopened = editor.observe("new Vulkan preview upload retired", lambda row:
                              video_at(row, first) and row["video"].get("uploadedSerial", 0) > 0)
    require(editor_pair(reopened), "Reopening video disturbed the saved dock topology")
    return {
        "build": initial["build"], "gpu": initial["gpu"], "validation": initial["validationEnabled"],
        "framebufferScale": initial["framebufferScale"], "styleDpiScale": initial["styleDpiScale"],
        "baseline": {"sceneOnly": resource_timing(initial), "withVideo": resource_timing(advanced)},
        "selectionBefore": picked["selectedPath"], "selectionAfterReplacement": picked_b["selectedPath"],
        "pointerOwnership": {"viewportIntoVideo": inside_video["selectedPath"],
                             "videoIntoViewport": picked_control["selectedPath"],
                             "videoIntoViewportSamePoll": same_poll_crossing},
        "rename": {"focusStatus": focused["gui"]["status"],
                   "edited": edited["sceneEditHistory"], "undone": undone["sceneEditHistory"]},
        "replaced": replaced["graphIdentity"], "status": picked_b["gui"]["status"],
        "video": {"seeked": selected_video["video"], "advanced": advanced["video"],
                  "released": released["video"], "reopened": reopened["video"]},
        "dock": {"sceneControls": docked["sceneControls"], "videoReview": docked["videoReview"]},
        "resizes": resized, "captures": captures, "submittedFrames": reopened["submittedFrames"],
    }


def verify_layout(editor, initial_dock):
    editor.ready()
    editor.observe("relaunched renderer ready", lambda row: row["submittedFrames"] >= 3)
    editor.menu("Video review")
    restored = editor.observe("saved separate docks restored automatically", editor_pair)
    for pane in ("sceneControls", "videoReview"):
        require(restored[pane]["dockId"] == initial_dock[pane]["dockId"], f"{pane} identity changed across restart")
    return {"sceneControls": restored["sceneControls"], "videoReview": restored["videoReview"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True, help="Shared editor-shell-fixture.json or its directory")
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private probe build")
    parser.add_argument("--expected-revision")
    parser.add_argument("--timeout", type=float, default=45)
    args = parser.parse_args()
    require(sys.platform.startswith("linux") and os.environ.get("DISPLAY") and shutil.which("xdotool"),
            "Run in a private Linux X11/Xvfb display with xdotool")
    fixture_path = args.fixture.resolve(strict=True)
    if fixture_path.is_dir():
        fixture_path /= "editor-shell-fixture.json"
    fixture = json.loads(fixture_path.read_text(encoding="utf-8"))
    paths = {key: (fixture_path.parent / fixture[key]).resolve(strict=True)
             for key in ("initialModel", "replacementModel", "video")}

    def inputs():
        return {name: hashlib.sha256(path.read_bytes()).hexdigest() for name, path in paths.items()}

    source_hashes = inputs()
    require(all(source_hashes[name] == fixture["files"][path.name]["sha256"] for name, path in paths.items()),
            "Shared fixture payload does not match its provenance")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="docked-editor-x11-", dir=args.output_dir.resolve()))
    print(f"Native X11 editor evidence {work}", flush=True)
    build = args.build_dir.resolve(strict=True)
    exe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith(("CONTAINER_RENDERER_MCP", "CONTAINER_ASSISTANT", "CONTAINER_VIDEO_"))}
    environment["CONTAINER_VIDEO_DECODE"] = "software"
    layout = work / "editor-layout.ini"
    width, height = fixture["windowSize"]
    desktop = X11Desktop(width, height)
    start = time.monotonic()
    try:
        initial = Editor(desktop, exe, work / "first", layout, paths["initialModel"], fixture, environment, args.timeout)
        try:
            report = exercise(initial, fixture, paths, work)
            initial.close()
        finally:
            initial.stop()
        require(layout.is_file() and "[Docking][Data]" in layout.read_text(encoding="utf-8"),
                "The production editor did not save its independent layout")
        restored = Editor(desktop, exe, work / "restored", layout, paths["replacementModel"], fixture, environment, args.timeout)
        try:
            report["restoredDock"] = verify_layout(restored, report["dock"])
            restored.close()
        finally:
            restored.stop()
    finally:
        desktop.close()
    if args.expected_revision:
        require(report["build"]["revision"] == args.expected_revision, "The probe does not match the requested revision")
    require(source_hashes == inputs(), "Editor layout, editing, or readback altered the fixture files")
    report.update({"schema": "container.docked-editor-shell-x11-regression", "version": 1, "wsi": "X11",
                   "elapsedSeconds": time.monotonic() - start, "layout": str(layout), "fixtureHashes": source_hashes})
    atomic_text(work / "results.json", json.dumps(report, indent=2) + "\n")
    require(report["pointerOwnership"]["videoIntoViewportSamePoll"],
            f"Immediate video-to-viewport click failed; a separately hovered click succeeded. See {work / 'results.json'}")
    print("PASS native X11 docked editor shell, recording pixels, viewport picking, undo and layout restore", flush=True)


if __name__ == "__main__":
    main()

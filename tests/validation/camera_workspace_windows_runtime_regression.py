#!/usr/bin/env python3
"""Verify the dockable native camera player's rendered frames and controls."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import ctypes
from ctypes import wintypes
from dataclasses import dataclass
import json
import math
import os
from pathlib import Path
import platform
import re
from tempfile import mkdtemp
import time

from PIL import Image

from camera_session_runtime_regression import (
    Clip, FRONT_ID, LATE_ID, REAR_ID, decode_charts, encode_source, ffprobe_frames, graceful_recording, index_frames,
    index_tracks, inspect_session, make_fixtures, probe_publisher, publish_clip, read_chart,
)
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from live_camera_rtsp_runtime_regression import loopback_port, require, start_relay, stop_owned, write_json
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja
from video_pts_fixtures import HEIGHT, WIDTH


PANEL = "Camera player"
ROBOT_B_FRONT = ("robot-b", "front")
ROBOT_B_REAR = ("robot-b", "rear")
LIVE_CLIPS = {
    FRONT_ID: Clip("a-front", 12, 0, 179, "front"),
    REAR_ID: Clip("a-rear", 20, 180, 359, "rear"),
    ROBOT_B_FRONT: Clip("b-front", 24, 360, 539, "front"),
    ROBOT_B_REAR: Clip("b-rear", 30, 540, 719, "rear"),
}
RECOVERED_FRONT = Clip("a-front-recovered", 12, 720, 899, "front")
LIVE_IDENTITIES = tuple(LIVE_CLIPS)

OBSERVATION = r"""
#pragma once
#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>

namespace camera_workspace_test {
inline std::uint64_t currentTile{};
inline int imageFrame{};
inline nlohmann::json images = nlohmann::json::object();
inline int widgetFrame{};
inline nlohmann::json widgets = nlohmann::json::object();
struct TileScope {
  explicit TileScope(std::uint64_t id) { currentTile = id; }
  ~TileScope() { currentTile = 0; }
};

inline bool observe(std::string_view label, bool result) {
  if (!label.starts_with("##")) label = label.substr(0, label.find("##"));
  auto key = std::string(label);
  if (currentTile) key += ":" + std::to_string(currentTile);
  if (widgetFrame != ImGui::GetFrameCount()) {
    widgetFrame = ImGui::GetFrameCount();
    widgets = nlohmann::json::object();
  }
  const auto origin = ImGui::GetMainViewport()->Pos;
  const auto lower = ImGui::GetItemRectMin(), upper = ImGui::GetItemRectMax();
  widgets[key] = {{"visible", ImGui::IsItemVisible()},
      {"disabled", bool(GImGui->LastItemData.ItemFlags & ImGuiItemFlags_Disabled)},
      {"center", {(lower.x + upper.x) / 2 - origin.x, (lower.y + upper.y) / 2 - origin.y}}};
  return keyboard_review_test::ObserveNativeWidget(key, result);
}

inline void image(std::uint64_t id, const std::array<ImVec2, 4>& points) {
  if (imageFrame != ImGui::GetFrameCount()) {
    imageFrame = ImGui::GetFrameCount();
    images = nlohmann::json::object();
  }
  const auto screen = ImGui::GetMainViewport()->Pos;
  const auto clip = ImGui::GetCurrentWindowRead()->ClipRect;
  auto quad = nlohmann::json::array();
  bool fullyVisible = true;
  for (const auto& point : points) {
    quad.push_back({point.x - screen.x, point.y - screen.y});
    fullyVisible &= point.x >= clip.Min.x - .5f && point.x <= clip.Max.x + .5f &&
                    point.y >= clip.Min.y - .5f && point.y <= clip.Max.y + .5f;
  }
  images[std::to_string(id)] = {{"quad", std::move(quad)}, {"fullyVisible", fullyVisible}};
}
}
"""

LAYOUT_ACTION = r"""
    } else if (action_ == "camera-layout" && frame_ == 0) {
      auto *panel = ImGui::FindWindowByName("Camera player");
      if (!panel) throw std::runtime_error("The camera-layout test needs an open panel");
      if (panel->DockId)
        ImGui::DockContextProcessUndockWindow(ImGui::GetCurrentContext(), panel);
      const auto size = command_->at("size").get<std::array<float, 2>>();
      const auto position = command_->at("position").get<std::array<float, 2>>();
      const auto origin = ImGui::GetMainViewport()->Pos;
      ImGui::SetWindowSize("Camera player", {size[0], size[1]});
      ImGui::SetWindowPos("Camera player", {origin.x + position[0], origin.y + position[1]});
      ImGui::SetWindowFocus("Camera player");
"""

PANEL_OBSERVATION = r"""
      if (const auto* panel = ImGui::FindWindowByName("Camera player")) {
        result["cameraDocked"] = panel->DockId != 0;
        result["cameraPanelSize"] = {panel->Size.x, panel->Size.y};
        result["cameraPanelVisible"] = panel->LastFrameActive == context->FrameCount &&
            !panel->Hidden && !panel->Collapsed;
      }
      if (camera_workspace_test::imageFrame == context->FrameCount)
        result["cameraImages"] = camera_workspace_test::images;
      if (camera_workspace_test::widgetFrame == context->FrameCount)
        result["cameraWidgetStates"] = camera_workspace_test::widgets;
"""

FRAME_OBSERVATION = r"""
  camera_workspace_test::image(tile.id, {
      rotate(-width / 2, -height / 2), rotate(width / 2, -height / 2),
      rotate(width / 2, height / 2), rotate(-width / 2, height / 2)});
"""


def camera_controls_probe_source(references):
    source = REPO / "src/utility/CameraWorkspaceControls.cpp"
    panel = source.read_text(encoding="utf-8")
    controls = ("Button", "BeginCombo", "Combo", "Selectable", "Checkbox", "InputTextWithHint", "CollapsingHeader")
    wrappers = [references, "#include <imgui_stdlib.h>", "#include <utility>", "namespace camera_workspace_test {"]
    for name in controls:
        wrappers += [
            f"template<class... Arguments> bool {name}(const char* label, Arguments&&... args) {{",
            f"  return observe(label, ImGui::{name}(label, std::forward<Arguments>(args)...));",
            "}",
        ]
        panel = panel.replace(f"ImGui::{name}(", f"camera_workspace_test::{name}(")
    panel = "\n".join([*wrappers, "}", panel])
    panel = replace_once(panel, "void CameraWorkspaceControls::drawTile(const CameraWorkspaceTileView& tile) {",
                        "void CameraWorkspaceControls::drawTile(const CameraWorkspaceTileView& tile) {\n"
                        "  camera_workspace_test::TileScope testTile{tile.id};")
    panel = replace_once(panel, "      rotate(width / 2, height / 2), rotate(-width / 2, height / 2));",
                        "      rotate(width / 2, height / 2), rotate(-width / 2, height / 2));\n" + FRAME_OBSERVATION)
    return source, panel, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/CameraWorkspaceControls.cpp.obj"


def build_probe(build, work, *, keyboard_probe=None, gui_probe=None, extra_sources=()):
    ninja = release_ninja(build)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    imgui_config = re.search(r"^imgui_DIR:[^=]+=(.+)$", cache, re.M)
    require(imgui_config, "The release CMake cache does not identify the linked ImGui package")
    imgui_include = Path(imgui_config[1]).resolve(strict=True).parents[1] / "include"
    internal_header = f'#include "{(imgui_include / "imgui_internal.h").as_posix()}"'

    def docking_headers(code):
        for header in ("imgui.h", "imgui_internal.h", "imgui_stdlib.h", "imgui_impl_glfw.h", "imgui_impl_vulkan.h"):
            code = code.replace(f"#include <{header}>", f'#include "{(imgui_include / header).as_posix()}"')
        return code

    common_observation = work / "camera_workspace_common_observation.h"
    common_observation.write_text(
        replace_once(OBSERVATION_HEADER.read_text(encoding="utf-8"), "#include <imgui_internal.h>", internal_header),
        encoding="utf-8",
    )
    observation = work / "camera_workspace_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    references = f'#include "{common_observation.as_posix()}"\n#include "{observation.as_posix()}"'
    probe_header = work / "camera_workspace_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"), "#include <imgui_internal.h>", internal_header)
    probe = replace_once(probe,
                         '#include "windows_keyboard_review_observation.h"', references)
    probe = replace_once(probe, "    if (scan & 0xff00u) parameters |= 1u << 24u;",
                         "    const bool dedicatedNavigation = (key >= VK_PRIOR && key <= VK_DOWN) ||\n"
                         "                                     key == VK_INSERT || key == VK_DELETE;\n"
                         "    if ((scan & 0xff00u) || dedicatedNavigation) parameters |= 1u << 24u;")
    probe = replace_once(probe, '    } else if (action_ == "diagnostics-size") {',
                         LAYOUT_ACTION + '    } else if (action_ == "diagnostics-size") {')
    probe = replace_once(probe, '      result["frame"] = context->FrameCount;',
                         PANEL_OBSERVATION + '      result["frame"] = context->FrameCount;')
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
    app = replace_once(app, "    renderer_->drawFrame(framebufferResized_);\n    if (renderer_->gfxCaptureComplete()) break;",
                       "    renderer_->drawFrame(framebufferResized_);\n"
                       "    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n"
                       "    if (renderer_->gfxCaptureComplete()) break;")

    gui_path = REPO / "src/utility/GuiManager.cpp"
    gui = replace_once(gui_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                       f'#include <imgui_stdlib.h>\n#include "{common_observation.as_posix()}"')
    gui = replace_once(gui, "  ImGui::NewFrame();",
                       "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    if gui_probe:
        gui = gui_probe(gui)

    sources = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
        camera_controls_probe_source(references),
        *extra_sources,
    )
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [
            pool.submit(compile_copy, ninja, build, work, path, docking_headers(code), target)
            for path, code, target in sources
        ]
        return link_probe(ninja, build, work, [job.result() for job in jobs])


def new_namespace(args, output):
    child_args = argparse.Namespace(**vars(args))
    child_args.output = output
    output.mkdir()
    return child_args


def recording_fixture(args):
    if args.archive_witness is not None:
        witness = args.archive_witness
    else:
        recorder = new_namespace(args, args.output / "archive-witness")
        witness = recorder.output
        graceful_recording(recorder, make_fixtures(recorder))
    archive = witness / "complete-session"
    if args.fixture_only:
        recording = json.loads((witness / "complete-inspect.json").read_bytes())
    else:
        recording = inspect_session(args, archive)
    require(recording["state"] == "complete", "The camera workspace fixture needs a committed archive")
    tracks = index_tracks(recording)
    require(tracks[FRONT_ID]["gaps"] and tracks[LATE_ID]["clock"]["domain"] == "unmapped",
            "The committed archive lacks a mapped gap or an unmapped track")
    return archive, witness / "fixtures" / "charts", tracks


def make_live_clips(args, charts):
    folder = args.output / "live-clips"
    folder.mkdir()
    with ThreadPoolExecutor(max_workers=4) as pool:
        tasks = [pool.submit(encode_source, args, clip, charts, folder) for clip in [*LIVE_CLIPS.values(), RECOVERED_FRONT]]
        for task in tasks:
            task.result()
    return folder


@dataclass(frozen=True)
class FixtureFeed:
    identity: tuple[str, str]
    relay: argparse.Namespace
    port: int
    process: object
    url: str

    def config(self):
        return {
            "robotId": self.identity[0], "cameraId": self.identity[1], "source": "rtsp", "url": self.url,
            "staleMs": 600, "retryMs": 250, "openTimeoutMs": 2400, "readTimeoutMs": 2200,
        }


def launch_feeds(stack, args, clips):
    result = {}
    for front, rear in [(FRONT_ID, REAR_ID), (ROBOT_B_FRONT, ROBOT_B_REAR)]:
        relay = new_namespace(args, args.output / f"relay-{front[0]}")
        port = loopback_port()
        start_relay(stack, relay, port)
        for identity in (front, rear):
            process, url = publish_clip(stack, relay, port, clips, LIVE_CLIPS[identity])
            result[identity] = FixtureFeed(identity, relay, port, process, url)
    return result


def fixture_probe(feeds):
    with ThreadPoolExecutor(max_workers=4) as pool:
        tasks = {
            identity: pool.submit(probe_publisher, feed.relay, feed.url, LIVE_CLIPS[identity])
            for identity, feed in feeds.items()
        }
        return {"/".join(identity): task.result() for identity, task in tasks.items()}


class MemoryCounters(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + [
        (name, ctypes.c_size_t) for name in (
            "PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
            "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage", "PeakPagefileUsage", "PrivateUsage",
        )
    ]


def working_set(process):
    counters = MemoryCounters(cb=ctypes.sizeof(MemoryCounters))
    read = ctypes.WinDLL("psapi", use_last_error=True).GetProcessMemoryInfo
    read.argtypes = [wintypes.HANDLE, ctypes.POINTER(MemoryCounters), wintypes.DWORD]
    read.restype = wintypes.BOOL
    if not read(int(process._handle), ctypes.byref(counters), counters.cb):
        raise ctypes.WinError(ctypes.get_last_error())
    return {
        "workingSetBytes": counters.WorkingSetSize,
        "peakWorkingSetBytes": counters.PeakWorkingSetSize,
        "privateCommitBytes": counters.PrivateUsage,
    }


def camera_tiles(document):
    rows = document["cameraPlayer"]["tiles"]
    tiles = {(row["source"], row["robotId"], row["cameraId"]): row for row in rows}
    require(len(tiles) == len(rows) == document["cameraPlayer"]["tileCount"], "Camera player duplicated a tile or source")
    return tiles


def named_tile(document, identity, source="live"):
    return camera_tiles(document).get((source, *identity))


def live_source_state(document, identity):
    return next(row for row in document["liveCameras"] if (row["robotId"], row["cameraId"]) == identity)


def live_ready(tile):
    return tile and tile["visible"] and tile["status"].casefold().startswith("live") and tile["presentedFrames"] > 0


class Workspace:
    def __init__(self, editor):
        self.editor = editor
        self.telemetry = editor.work / "camera-player.telemetry.json"

    def ui(self):
        return self.editor.keyboard("wait", frames=2)

    def observe(self):
        self.editor.keyboard("telemetry", path=str(self.telemetry))
        return json.loads(self.telemetry.read_bytes())

    def wait(self, name, predicate, timeout=20):
        def find():
            document = self.observe()
            return document if "cameraPlayer" in document and predicate(document) else None
        return self.editor.wait(name, find, timeout=timeout)

    def click(self, label):
        position = self.editor.wait(
            f"the native camera widget {label}",
            lambda: self.ui().get("nativeWidgets", {}).get(label),
            timeout=10,
        )
        return self.editor.keyboard("click", position=[round(axis) for axis in position])

    def enter(self, label, value):
        self.click(label)
        active = self.ui()
        require(active["wantTextInput"] and active["navWindow"] == PANEL, f"{label} did not receive native input focus")
        self.editor.keys("Ctrl", "A")
        self.editor.keyboard("text", text=str(value))
        self.editor.keys("Enter")

    def setup(self):
        initial = self.editor.wait("the Camera player window", lambda: (self.ui() or {}).get("cameraPanelVisible"))
        require(initial, "The camera player did not open")
        default = self.ui()
        framebuffer_width, framebuffer_height = default["nativeClientSize"]
        # Give all four real image quads room while keeping the viewport visible to the left.
        self.editor.keyboard("camera-layout", position=[220, 32], size=[framebuffer_width - 245, framebuffer_height - 54])
        self.set_sources(False)
        return {"initiallyDocked": default["cameraDocked"], "nativeClientSize": default["nativeClientSize"]}

    def set_sources(self, expanded):
        shown = "##Live source" in self.ui().get("nativeWidgets", {})
        if shown != expanded:
            self.click("Sources")

    def set_columns(self, old, target):
        require(abs(old - target) == 1, "The regression changes one adjacent native combo entry at a time")
        self.click("##CameraColumns")
        popup = self.ui()
        require(popup["navWindow"].startswith("##Combo") and popup["navId"] != 0,
                "The column combo did not focus its current native option")
        adjacent = self.editor.keys("Down" if target > old else "Up")
        require(adjacent["navId"] != popup["navId"] and adjacent["focusVisible"],
                "The native arrow key did not focus the adjacent column option")
        self.editor.keys("Enter")
        state = self.wait(f"{target} camera grid columns", lambda doc: doc["cameraPlayer"]["columns"] == target)
        return state["cameraPlayer"]["columns"]

    def capture(self, name, selected):
        """Decode numbered source pixels from the actual Vulkan UI capture."""
        codes = {str(tile["id"]): (label, allowed) for label, (tile, allowed) in selected.items()}

        def await_layout():
            state = self.ui()
            images = state.get("cameraImages", {})
            return state if all(images.get(code, {}).get("fullyVisible") for code in codes) else None

        layout = self.editor.wait(f"visible camera image geometry for {name}", await_layout, timeout=12)
        screenshot = self.editor.capture(name + ".png")
        receipt = screenshot.with_suffix(".png.capture.json")
        self.editor.wait("camera player screenshot receipt", receipt.is_file, timeout=12)
        require(json.loads(receipt.read_bytes())["includesUi"], f"Camera player screenshot omitted UI: {receipt}")
        with Image.open(screenshot) as source:
            image = source.convert("RGB")
        image_scale_x, image_scale_y = (
            image.width / layout["nativeClientSize"][0],
            image.height / layout["nativeClientSize"][1],
        )

        evidence = {}
        for code, (label, allowed) in codes.items():
            top_left, top_right, _, bottom_left = layout["cameraImages"][code]["quad"]
            x_span = math.dist(top_left, top_right)
            y_span = math.dist(top_left, bottom_left)
            require(y_span >= 40 and math.isclose(x_span / y_span, WIDTH / HEIGHT, rel_tol=0.025),
                    f"{label} did not preserve the numbered fixture's aspect ratio")

            def sample(x, y):
                u, v = (x + .5) / WIDTH, (y + .5) / HEIGHT
                screen_x = top_left[0] + (top_right[0] - top_left[0]) * u + (bottom_left[0] - top_left[0]) * v
                screen_y = top_left[1] + (top_right[1] - top_left[1]) * u + (bottom_left[1] - top_left[1]) * v
                return image.getpixel((round(screen_x * image_scale_x), round(screen_y * image_scale_y)))

            frame_id = read_chart(sample, f"{label} on {screenshot.name}", 28)
            require(frame_id in allowed, f"{label} rendered unexpected visible frame ID {frame_id}, expected {allowed}")
            evidence[label] = {"visibleId": frame_id, "width": x_span, "height": y_span}
        return {"image": str(screenshot), "tiles": evidence, "editorFrame": layout["frame"]}


def live_pixels(document, identities, active_clips):
    return {
        "/".join(identity): (
            named_tile(document, identity), range(active_clips[identity].first_id, active_clips[identity].last_id + 1),
        )
        for identity in identities
    }


def tile_counts(document, identities):
    return {identity: named_tile(document, identity)["presentedFrames"] for identity in identities}


def snapshot_resources(workspace, document):
    row = document["cameraPlayer"]
    memory = working_set(workspace.editor.process)
    require(memory["workingSetBytes"] > 0 and memory["peakWorkingSetBytes"] >= memory["workingSetBytes"],
            "Windows process working set measurements were unavailable")
    return {
        "cpu": memory, "gpuBytes": row["gpuBytes"], "retainedRgbaBytes": row["retainedRgbaBytes"],
        "tileGpuBytes": {str(tile["id"]): tile["gpuBytes"] for tile in row["tiles"]},
    }


def verify_live(stack, args, workspace, clips, feeds):
    layout = workspace.setup()
    initial = workspace.wait(
        "four independent live camera tiles",
        lambda doc: all(live_ready(named_tile(doc, identity)) for identity in LIVE_IDENTITIES),
    )
    require(initial["cameraPlayer"]["columns"] == 2, "Initial camera player is not a two-column grid")
    start_counts = tile_counts(initial, LIVE_IDENTITIES)
    started = time.monotonic()
    first_pixels = workspace.capture("four-live-cameras", live_pixels(initial, LIVE_IDENTITIES, LIVE_CLIPS))
    widgets = workspace.ui().get("nativeWidgets", {})
    for tile in camera_tiles(initial).values():
        require(f"Previous frame:{tile['id']}" not in widgets and f"Seek tile:{tile['id']}" not in widgets,
                "A live tile advertised rewind controls without a retained timeline")
    rates_state = workspace.wait(
        "a common live presentation measurement interval",
        lambda doc: time.monotonic() - started >= 2.0
        and all(tile_counts(doc, LIVE_IDENTITIES)[identity] - start_counts[identity] >= 5 for identity in LIVE_IDENTITIES),
    )
    seconds = time.monotonic() - started
    rates = {}
    for identity, clip in LIVE_CLIPS.items():
        tile = named_tile(rates_state, identity)
        measured_fps = (tile["presentedFrames"] - start_counts[identity]) / seconds
        require(2 < measured_fps < clip.rate * 1.4, f"Implausible presentation rate for {identity}: {measured_fps}")
        require(tile["presentationFps"] > 0 and tile["latenessMs"] is not None and math.isfinite(tile["latenessMs"]),
                f"Native presentation/lateness was not measured for {identity}")
        rates["/".join(identity)] = {
            "inputFps": clip.rate, "observedFps": measured_fps, "telemetryFps": tile["presentationFps"],
            "latenessMs": tile["latenessMs"], "presentedFrames": tile["presentedFrames"],
        }
    initial_memory = snapshot_resources(workspace, rates_state)
    require(initial_memory["gpuBytes"] > 0 and all(initial_memory["tileGpuBytes"].values()), "Camera textures were not allocated")

    columns = [workspace.set_columns(2, 3), workspace.set_columns(3, 2)]
    front_id = named_tile(rates_state, FRONT_ID)["id"]
    workspace.click(f"Pin:{front_id}")
    pinned = workspace.wait("enlarged front camera", lambda doc: doc["cameraPlayer"]["pinnedTile"] == front_id)
    pinned_pixels = workspace.capture("pinned-front-camera", live_pixels(pinned, (FRONT_ID,), LIVE_CLIPS))
    require(
        pinned_pixels["tiles"]["robot-a/front"]["width"] > first_pixels["tiles"]["robot-a/front"]["width"] * 1.3,
        "Pinning did not enlarge the rendered image",
    )
    focus = workspace.editor.focus(f"Unpin:{front_id}", PANEL)
    require(focus["navWindow"] == PANEL and focus["keyboardNavigation"], "Native Tab focus did not reach the camera player")
    workspace.editor.keys("Enter")
    workspace.wait("native keyboard unpin", lambda doc: doc["cameraPlayer"]["pinnedTile"] is None)

    workspace.click(f"Hold:{front_id}")
    held = workspace.wait("held front camera", lambda doc:
                          "held" in named_tile(doc, FRONT_ID)["status"].casefold()
                          or named_tile(doc, FRONT_ID).get("liveHeld") is True)
    held_count = named_tile(held, FRONT_ID)["presentedFrames"]
    rear_count = named_tile(held, REAR_ID)["presentedFrames"]
    workspace.wait("a held front frame with the rear still changing", lambda doc:
                   named_tile(doc, FRONT_ID)["presentedFrames"] == held_count
                   and named_tile(doc, REAR_ID)["presentedFrames"] >= rear_count + 3)
    workspace.click(f"Return to live:{front_id}")
    workspace.wait("return to current live front frames", lambda doc:
                   live_ready(named_tile(doc, FRONT_ID))
                   and named_tile(doc, FRONT_ID)["presentedFrames"] > held_count)

    stop_owned(feeds[FRONT_ID].process)
    unaffected = tuple(identity for identity in LIVE_IDENTITIES if identity != FRONT_ID)
    dropped = workspace.wait("one disconnected front camera and three live cameras", lambda doc:
                             not live_ready(named_tile(doc, FRONT_ID))
                             and all(live_ready(named_tile(doc, identity)) for identity in unaffected))
    dropped_counts = tile_counts(dropped, unaffected)
    other_players = workspace.wait("the other three cameras advance through the outage", lambda doc:
                                  not live_ready(named_tile(doc, FRONT_ID)) and all(
                                      live_ready(named_tile(doc, identity)) and
                                      named_tile(doc, identity)["presentedFrames"] >= dropped_counts[identity] + 3
                                      for identity in unaffected))
    outage_pixels = workspace.capture("three-live-during-dropout", live_pixels(other_players, unaffected, LIVE_CLIPS))
    require(outage_pixels["editorFrame"] > first_pixels["editorFrame"], "Editor frame loop stopped advancing during the dropout")
    require(all(
        outage_pixels["tiles"]["/".join(identity)]["visibleId"] != first_pixels["tiles"]["/".join(identity)]["visibleId"]
        for identity in unaffected
    ), "An unaffected camera did not present a different visible frame during the dropout")
    require("live" not in named_tile(other_players, FRONT_ID)["status"].casefold()
            or "stale" in named_tile(other_players, FRONT_ID)["status"].casefold(), "Dropout lacked visible health status")

    feed = feeds[FRONT_ID]
    recovered, _ = publish_clip(stack, feed.relay, feed.port, clips, RECOVERED_FRONT)
    workspace.click(f"Reconnect:{front_id}")
    workspace.wait("reconnected front camera", lambda doc:
                   live_ready(named_tile(doc, FRONT_ID))
                   and live_source_state(doc, FRONT_ID)["reconnects"] > live_source_state(other_players, FRONT_ID)["reconnects"]
                   and named_tile(doc, FRONT_ID)["presentedFrames"] > held_count)
    recovered_state = workspace.wait(
        "all recovered live tiles", lambda doc: all(live_ready(named_tile(doc, identity)) for identity in LIVE_IDENTITIES),
    )
    recovered_clips = {**LIVE_CLIPS, FRONT_ID: RECOVERED_FRONT}
    recovered_pixels = workspace.capture("four-live-reconnected", live_pixels(recovered_state, LIVE_IDENTITIES, recovered_clips))
    require(recovered.poll() is None, "Reconnected H.264 publisher exited")

    before_remove = snapshot_resources(workspace, recovered_state)
    workspace.click(f"Remove:{front_id}")
    removed = workspace.wait("front tile and its Vulkan allocations retired", lambda doc:
                             named_tile(doc, FRONT_ID) is None and doc["cameraPlayer"]["tileCount"] == 3
                             and live_source_state(doc, FRONT_ID)["state"] == "waiting"
                             and live_source_state(doc, FRONT_ID)["width"] == 0
                             and 0 < doc["cameraPlayer"]["gpuBytes"] < before_remove["gpuBytes"])
    after_remove = snapshot_resources(workspace, removed)
    workspace.set_sources(True)
    workspace.click("##Live source")
    workspace.click("robot-a / front")
    workspace.click("Add live source")
    workspace.set_sources(False)
    reopened = workspace.wait("reopened front tile presents a fresh Vulkan texture", lambda doc:
                              live_ready(named_tile(doc, FRONT_ID)) and named_tile(doc, FRONT_ID)["id"] != front_id
                              and named_tile(doc, FRONT_ID)["gpuBytes"] > 0)
    reopened_pixels = workspace.capture("four-live-reopened", live_pixels(reopened, LIVE_IDENTITIES, recovered_clips))
    after_reopen = snapshot_resources(workspace, reopened)
    require(after_reopen["gpuBytes"] <= before_remove["gpuBytes"], "Reopening a camera tile leaked live Vulkan allocations")
    return {
        "layout": layout, "columns": columns, "build": initial["build"],
        "hardware": {
            "platform": platform.platform(), "processor": platform.processor(), "logicalCpus": os.cpu_count(),
            "gpuAdapter": initial["gpu"], "vulkanDriverVersion": initial["driverVersion"],
        },
        "rates": rates, "workingSetAndGpu": {"active": initial_memory, "removed": after_remove, "reopened": after_reopen},
        "nativeFocus": {"window": focus["navWindow"], "widget": focus["focusedWidget"]},
        "screenshots": {"live": first_pixels, "pinned": pinned_pixels, "dropout": outage_pixels,
                        "reconnected": recovered_pixels, "reopened": reopened_pixels},
    }


def visible_reference(args, archive, track, indexed, cache):
    segment, frame = indexed
    media = archive / track["directory"] / segment["media"]
    if media not in cache:
        _, frames = ffprobe_frames(args, media)
        ids = decode_charts(args, media, max_frames=len(frames))
        require(len(frames) == len(ids), f"Archive media/visible frame disagreement in {media}")
        cache[media] = {int(row["pts"]): frame_id for row, frame_id in zip(frames, ids, strict=True)}
    return cache[media][frame["outputPts"]]


def frame_at(track, cursor):
    return next(
        ((segment, frame) for segment, frame in index_frames(track)
         if frame["sessionNs"] is not None and frame["sessionNs"] <= cursor < frame["sessionEndNs"]),
        None,
    )


def mapped_archive_tile(tile, indexed_frame):
    return tile and tile["visible"] and tile["presentedFrames"] > 0 and tile["sessionTimeNs"] == indexed_frame["sessionNs"]


def archive_media_offset(segment, pts):
    ticks = pts - segment["frames"][0]["outputPts"]
    time_base = segment["timeBase"]
    divisor = time_base["denominator"]
    return (ticks * time_base["numerator"] * 1_000_000_000 + divisor - 1) // divisor


def archive_media_end(track):
    return sum(archive_media_offset(segment, segment["frames"][-1]["outputPts"] +
                                   segment["frames"][-1]["outputDurationPts"]) for segment in track["segments"])


def verify_archive_exact_eof(workspace, track):
    first = track["segments"][0]["frames"][0]
    media_end = archive_media_end(track)
    indexed_media = []
    media_origin = 0
    for segment in track["segments"]:
        frames = segment["frames"]
        for frame in frames:
            indexed_media.append((frame, media_origin + archive_media_offset(segment, frame["outputPts"])))
        media_origin += archive_media_offset(segment, frames[-1]["outputPts"] + frames[-1]["outputDurationPts"])
    require(len(indexed_media) >= 3, "The archive EOF witness needs distinct first, last and prior indexed frames")
    last_frame, last_time = indexed_media[-1]
    prior_frame, prior_time = indexed_media[-2]

    def tile(doc):
        return named_tile(doc, LATE_ID, "archive")

    def first_visible(doc):
        view = tile(doc)
        return (view and not view["followsSession"] and view["visible"] and view["frameTimeNs"] == 0
                and view["frameId"] == first["frameId"] and view["centerRgb"] is not None)

    start = workspace.wait("the independent archive's first decoded frame", first_visible)
    initial = tile(start)
    tile_id = initial["id"]
    group = start["cameraPlayer"]["session"]
    require(group["loaded"] and not group["playing"], "The independent playback witness needs a paused group timeline")
    workspace.click(f"Pin:{tile_id}")
    workspace.wait("the independent archive tile pinned", lambda doc: doc["cameraPlayer"]["pinnedTile"] == tile_id)
    workspace.click(f"##Playback speed:{tile_id}")
    workspace.click(f"0.25×:{tile_id}")
    workspace.wait("slower independent archive playback", lambda doc: tile(doc)["speed"] == .25)

    def control_state(label):
        key = f"{label}:{tile_id}"
        state = workspace.ui().get("cameraWidgetStates", {}).get(key)
        require(state and state["visible"], f"The actual native camera control {key} was not visible: {state}")
        return state

    def capture_controls(name):
        screenshot = workspace.editor.capture(name + ".png")
        receipt = screenshot.with_suffix(".png.capture.json")
        workspace.editor.wait("camera control screenshot receipt", receipt.is_file, timeout=12)
        require(json.loads(receipt.read_bytes())["includesUi"], f"Camera control screenshot omitted UI: {receipt}")
        return str(screenshot)

    ready_widgets = workspace.ui().get("nativeWidgets", {})
    require(f"Play:{tile_id}" in ready_widgets, "Play must remain available on a decoded independent archive frame")
    workspace.enter(f"##CameraTileTimeNs:{tile_id}", -1)
    before_start = workspace.wait("a before-start archive seek to clear the preview", lambda doc:
                                  tile(doc)["requestedTimeNs"] == -1 and tile(doc)["frameId"] is None
                                  and not tile(doc)["visible"] and not tile(doc)["playing"])
    before_start_widgets = workspace.ui().get("nativeWidgets", {})
    before_start_image = capture_controls("archive-before-start-play")
    write_json(workspace.editor.work / "archive-before-start-play.json",
               {"tile": tile(before_start), "enabledWidgets": before_start_widgets, "screenshot": before_start_image})
    # Existing probes omit disabled items from nativeWidgets. Check this first
    # so the unmodified pre-fix probe remains a direct native red baseline.
    require(f"Play:{tile_id}" not in before_start_widgets,
            "Play must be disabled at a blank before-start archive position; the native widget is still enabled")
    for label in ("Seek tile", "Previous frame"):
        require(f"{label}:{tile_id}" in before_start_widgets,
                f"{label} must remain available to recover from a blank archive position")
    before_start_controls = {label: control_state(label) for label in ("Play", "Seek tile", "Previous frame")}
    require(before_start_controls["Play"]["disabled"],
            f"Play must be disabled at a blank before-start archive position: {before_start_controls}")
    for label in ("Seek tile", "Previous frame"):
        require(not before_start_controls[label]["disabled"],
                f"{label} must remain available to recover from a blank archive position")
    workspace.editor.keyboard("click", position=[round(axis) for axis in before_start_controls["Play"]["center"]])
    disabled_play = workspace.observe()
    require(tile(disabled_play)["requestedTimeNs"] == -1 and tile(disabled_play)["frameId"] is None
            and not tile(disabled_play)["visible"] and not tile(disabled_play)["playing"],
            "Clicking the disabled native Play button changed the blank archive state")
    workspace.click(f"Previous frame:{tile_id}")
    recovered_previous = workspace.wait("Previous to recover the first indexed frame from before-start", first_visible)
    ready_play = control_state("Play")
    require(not ready_play["disabled"], "Recovering an archive frame must enable Play")

    workspace.enter(f"##CameraTileTimeNs:{tile_id}", -1)
    workspace.wait("a second before-start archive seek to clear the preview", lambda doc:
                   tile(doc)["requestedTimeNs"] == -1 and tile(doc)["frameId"] is None and not tile(doc)["visible"])
    workspace.click(f"##CameraTileTimeNs:{tile_id}")
    workspace.editor.keys("Ctrl", "A")
    workspace.editor.keyboard("text", text="0")
    workspace.click(f"Seek tile:{tile_id}")
    recovered_seek = workspace.wait("Seek tile to recover the first indexed frame from before-start", first_visible)
    require(not control_state("Play")["disabled"], "Seeking to an archive frame must enable Play")

    workspace.enter(f"##CameraTileTimeNs:{tile_id}", media_end)
    ended = workspace.wait("the exact archive EOF seek to clear the preview", lambda doc:
                            tile(doc)["requestedTimeNs"] == media_end and tile(doc)["status"] == "Ended"
                            and tile(doc)["frameId"] is None and not tile(doc)["visible"] and not tile(doc)["playing"])

    def stepped_to(doc, frame, media_time, previous):
        view = tile(doc)
        return (view and not view["followsSession"] and view["visible"] and not view["playing"]
                and view["status"] == "Unsynchronized" and view["sessionTimeNs"] is None
                and view["frameId"] == frame["frameId"] and view["frameTimeNs"] == media_time
                and view["requestedTimeNs"] == media_time and view["centerRgb"] is not None
                and view["presentedSerial"] > tile(previous)["presentedSerial"])

    workspace.click(f"Previous frame:{tile_id}")
    last = workspace.wait("Previous at blank EOF to present the last indexed frame", lambda doc:
                          stepped_to(doc, last_frame, last_time, ended))
    workspace.click(f"Previous frame:{tile_id}")
    prior = workspace.wait("Previous from the last frame to present the prior indexed frame", lambda doc:
                           stepped_to(doc, prior_frame, prior_time, last))
    workspace.enter(f"##CameraTileTimeNs:{tile_id}", media_end)
    ended_again = workspace.wait("the second exact EOF seek to clear the stepped preview", lambda doc:
                                  tile(doc)["requestedTimeNs"] == media_end and tile(doc)["status"] == "Ended"
                                  and tile(doc)["frameId"] is None and not tile(doc)["visible"] and not tile(doc)["playing"])

    eof_play = control_state("Play")
    require(not eof_play["disabled"], "Play must remain available to restart an archive at exact EOF")
    eof_image = capture_controls("archive-eof-play")
    workspace.click(f"Play:{tile_id}")
    restarted = workspace.wait("Play after exact EOF to present the first archived frame", lambda doc:
                               first_visible(doc) and tile(doc)["playing"]
                               and tile(doc)["presentedSerial"] > tile(ended_again)["presentedSerial"])
    require(tile(restarted)["centerRgb"] == initial["centerRgb"], "Restarted first-frame RGB differs from the original preview")
    playing_pause = control_state("Pause")
    require(not playing_pause["disabled"], "Pause must remain available during independent archive playback")
    workspace.click(f"Pause:{tile_id}")
    paused = workspace.wait("independent archive paused after restarting", lambda doc: not tile(doc)["playing"])
    paused_play = control_state("Play")
    require(not paused_play["disabled"], "Play must remain available after pausing an archive")
    for state in (before_start, disabled_play, recovered_previous, recovered_seek,
                  ended, last, prior, ended_again, restarted, paused):
        session = state["cameraPlayer"]["session"]
        require(session["cursorNs"] == group["cursorNs"] and not session["playing"],
                "Independent archive playback moved the paused group timeline")
    workspace.click(f"Unpin:{tile_id}")
    workspace.wait("the archive grid restored", lambda doc: doc["cameraPlayer"]["pinnedTile"] is None)
    return {"build": start["build"], "mediaEndNs": media_end, "initial": initial,
            "ended": tile(ended), "previousLast": tile(last), "previousPrior": tile(prior),
            "endedAgain": tile(ended_again), "restarted": tile(restarted), "paused": tile(paused),
            "beforeStart": tile(before_start), "disabledPlayClick": tile(disabled_play),
            "recoveredPrevious": tile(recovered_previous), "recoveredSeek": tile(recovered_seek),
            "playControls": {"ready": ready_play, "beforeStart": before_start_controls,
                             "eof": eof_play, "playingPause": playing_pause, "paused": paused_play},
            "controlScreenshots": {"beforeStart": before_start_image, "eof": eof_image},
            "groupCursorNs": group["cursorNs"]}


def verify_archive(args, workspace, archive, tracks, clips):
    layout = workspace.setup()
    initial = workspace.wait(
        "three indexed archive tiles and one live tile in the same camera player",
        lambda doc: doc["cameraPlayer"]["session"]["loaded"] and doc["cameraPlayer"]["tileCount"] == 4
        and all(named_tile(doc, identity, "archive") for identity in (FRONT_ID, REAR_ID, LATE_ID))
        and named_tile(doc, LATE_ID, "archive")["presentedFrames"] > 0
        and live_ready(named_tile(doc, ROBOT_B_FRONT)),
    )
    front_id = named_tile(initial, FRONT_ID, "archive")["id"]
    late_frame_id = named_tile(initial, LATE_ID, "archive")["frameId"]
    late_entry = next(entry for entry in index_frames(tracks[LATE_ID]) if entry[1]["frameId"] == late_frame_id)
    front_entries = [(segment, frame) for segment, frame in index_frames(tracks[FRONT_ID]) if frame["sessionNs"] is not None]
    gap = max(
        (row for row in tracks[FRONT_ID]["gaps"] if row["reason"] == "disconnected"),
        key=lambda row: row["endNs"] - row["startNs"],
    )
    before_entries = [entry for entry in front_entries if entry[1]["sessionNs"] < gap["startNs"]
                      and frame_at(tracks[REAR_ID], entry[1]["sessionNs"])]
    recovered_entries = [entry for entry in front_entries if entry[1]["sessionNs"] >= gap["endNs"]
                         and frame_at(tracks[REAR_ID], entry[1]["sessionNs"])]
    require(len(before_entries) >= 3 and recovered_entries, "Archive fixture lacks overlapping mapped frames")
    before = before_entries[len(before_entries) // 2]
    returned = recovered_entries[min(4, len(recovered_entries) - 1)]
    gap_rear = next(
        entry for entry in index_frames(tracks[REAR_ID])
        if entry[1]["sessionNs"] is not None and gap["startNs"] < entry[1]["sessionNs"] < gap["endNs"]
    )
    cache = {}

    def assert_selected(label, cursor, bracket_front, bracket_rear):
        workspace.enter("##CameraGroupTimeNs", cursor)
        state = workspace.wait(
            label, lambda doc: doc["cameraPlayer"]["session"]["cursorNs"] == cursor
            and mapped_archive_tile(named_tile(doc, REAR_ID, "archive"), bracket_rear[1])
            and (
                mapped_archive_tile(named_tile(doc, FRONT_ID, "archive"), bracket_front[1])
                if bracket_front else "gap" in named_tile(doc, FRONT_ID, "archive")["status"].casefold()
            ),
        )
        survey = named_tile(state, LATE_ID, "archive")
        require("unsynchron" in survey["status"].casefold() and survey["sessionTimeNs"] is None,
                "Unmapped archive tile acquired a fabricated session position")
        require(survey["frameId"] == late_frame_id and survey["followsSession"] is False,
                "A session seek changed the independent unsynchronized archive position")
        live = named_tile(state, ROBOT_B_FRONT)
        require(live_ready(live), "The live camera did not keep presenting beside archive playback")
        require(live["sessionUnavailable"] and live["sessionTimeNs"] is None,
                "The host-receive-only live camera acquired a fabricated session mapping")
        selected = {
            "archive rear": (named_tile(state, REAR_ID, "archive"),
                             {visible_reference(args, archive, tracks[REAR_ID], bracket_rear, cache)}),
            "archive survey (unmapped)": (survey, {visible_reference(args, archive, tracks[LATE_ID], late_entry, cache)}),
            "live robot-b/front": (live, range(LIVE_CLIPS[ROBOT_B_FRONT].first_id, LIVE_CLIPS[ROBOT_B_FRONT].last_id + 1)),
        }
        if bracket_front:
            selected["archive front"] = (
                named_tile(state, FRONT_ID, "archive"),
                {visible_reference(args, archive, tracks[FRONT_ID], bracket_front, cache)},
            )
        evidence = workspace.capture(label, selected)
        images = workspace.ui().get("cameraImages", {})
        if not bracket_front:
            require(str(front_id) not in images, "Archive front reused a prior image across its recorded gap")
        return evidence, state

    before_cursor = before[1]["sessionNs"]
    before_image, before_state = assert_selected(
        "archive-before-gap", before_cursor, before, frame_at(tracks[REAR_ID], before_cursor),
    )
    gap_image, gap_state = assert_selected("archive-gap", gap_rear[1]["sessionNs"], None, gap_rear)
    resumed_cursor = returned[1]["sessionNs"]
    resumed_image, resumed_state = assert_selected(
        "archive-resumed", resumed_cursor, returned, frame_at(tracks[REAR_ID], resumed_cursor),
    )
    require(
        named_tile(resumed_state, ROBOT_B_FRONT)["presentedFrames"] > named_tile(before_state, ROBOT_B_FRONT)["presentedFrames"],
        "The live feed did not advance while the group timeline was scrubbed",
    )

    workspace.click(f"Follow session:{front_id}")
    next_entry = front_entries[front_entries.index(returned) + 1]
    workspace.editor.focus(f"Next frame:{front_id}", PANEL)
    workspace.editor.keys("Enter")
    independently_stepped = workspace.wait(
        "keyboard next frame on the independent archive tile",
        lambda doc: doc["cameraPlayer"]["session"]["cursorNs"] == resumed_cursor
        and mapped_archive_tile(named_tile(doc, FRONT_ID, "archive"), next_entry[1])
        and named_tile(doc, REAR_ID, "archive")["sessionTimeNs"] == named_tile(resumed_state, REAR_ID, "archive")["sessionTimeNs"],
    )
    next_image = workspace.capture("archive-next-frame", {
        "archive front": (named_tile(independently_stepped, FRONT_ID, "archive"),
                          {visible_reference(args, archive, tracks[FRONT_ID], next_entry, cache)}),
    })
    workspace.editor.focus(f"Previous frame:{front_id}", PANEL, reverse=True)
    workspace.editor.keys("Enter")
    workspace.wait("keyboard previous frame on the independent archive tile", lambda doc:
                   doc["cameraPlayer"]["session"]["cursorNs"] == resumed_cursor
                   and mapped_archive_tile(named_tile(doc, FRONT_ID, "archive"), returned[1]))
    workspace.click(f"Follow session:{front_id}")

    workspace.click("##Session speed")
    workspace.click("2×")
    workspace.wait("recorded group speed multiplier", lambda doc: doc["cameraPlayer"]["session"]["speed"] == 2.0)
    workspace.editor.focus("Play session", PANEL)
    workspace.editor.keys("Enter")
    playing = workspace.wait("shared session playing", lambda doc: doc["cameraPlayer"]["session"]["playing"]
                             and doc["cameraPlayer"]["session"]["cursorNs"] > resumed_cursor)
    workspace.editor.focus("Pause session", PANEL)
    workspace.editor.keys("Enter")
    paused = workspace.wait("shared session paused", lambda doc: not doc["cameraPlayer"]["session"]["playing"])
    require(paused["cameraPlayer"]["session"]["cursorNs"] >= playing["cameraPlayer"]["session"]["cursorNs"],
            "Pause rewound the shared archive cursor")
    exact_eof = verify_archive_exact_eof(workspace, tracks[LATE_ID])

    workspace.set_sources(True)
    live_clip = LIVE_CLIPS[ROBOT_B_FRONT]
    workspace.enter("##CameraRecordingPath", live_clip.path(clips))
    file_state = workspace.wait(
        "local video file decoded alongside the live source and archive",
        lambda doc: any(
            row["source"] == "file" and (row["width"], row["height"]) == (WIDTH, HEIGHT)
            for row in doc["cameraPlayer"]["tiles"]
        ),
    )
    file_tile, = (row for row in file_state["cameraPlayer"]["tiles"] if row["source"] == "file")
    require(file_tile["sessionUnavailable"] and file_tile["sessionTimeNs"] is None,
            "The standalone local file acquired a fabricated session mapping")
    workspace.editor.focus(f"Pin:{file_tile['id']}", PANEL)
    workspace.editor.keys("Enter")
    pinned_file = workspace.wait(
        "local recorded file pinned and presented",
        lambda doc: doc["cameraPlayer"]["pinnedTile"] == file_tile["id"] and any(
            row["id"] == file_tile["id"] and row["visible"] and row["presentedFrames"] > 0
            for row in doc["cameraPlayer"]["tiles"]
        ),
    )
    opened_file, = (row for row in pinned_file["cameraPlayer"]["tiles"] if row["source"] == "file")
    file_image = workspace.capture("local-recording-pinned", {"local file": (opened_file, {live_clip.first_id})})
    return {
        "layout": layout, "build": initial["build"], "gpuAdapter": initial["gpu"],
        "gap": gap, "workingSetAndGpu": snapshot_resources(workspace, resumed_state),
        "healthInGap": named_tile(gap_state, FRONT_ID, "archive")["status"],
        "unsynchronizedStatus": named_tile(gap_state, LATE_ID, "archive")["status"],
        "exactEofReplay": exact_eof,
        "screenshots": {"before": before_image, "gap": gap_image, "resumed": resumed_image, "next": next_image,
                        "localFile": file_image},
    }


def run_editor(args, probe, label, feeds, exercise, archive=None):
    editor_parent = args.output / label
    editor_parent.mkdir()
    settings = editor_parent / "vk_layer_settings.txt"
    settings.write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    environment = {
        **os.environ, "VK_LAYER_SETTINGS_PATH": str(editor_parent), "VK_LOADER_DEBUG": "layer",
        "VK_LOADER_LAYERS_DISABLE": "~implicit~",
    }
    height = "2160" if archive is not None else "1620"
    options = [
        "--hidden", "--validation", "--width", "1560", "--height", height, "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
        "--model", str(REPO / "models/validation/cornell_box_local_light.gltf"),
    ]
    if feeds:
        config = editor_parent / "live-cameras.json"
        write_json(config, {"version": 1, "feeds": [feed.config() for feed in feeds]})
        options += ["--live-cameras", str(config)]
    if archive is not None:
        options += ["--camera-session", str(archive)]
    editor = CaptureEditor(probe, editor_parent / "editor", environment, options)
    try:
        result = exercise(Workspace(editor))
        if args.expected_revision:
            require(result["build"]["revision"] == args.expected_revision, "The native editor did not match the requested revision")
        editor.close()
        return result
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def exercise_workspace(stack, args, archive, tracks, clips, feeds):
    probe = args.probe_exe or build_probe(args.build_dir, args.output)
    live = run_editor(args, probe, "live", feeds.values(),
                      lambda workspace: verify_live(stack, args, workspace, clips, feeds))
    write_json(args.output / "live-results.json", live)
    archived = run_editor(args, probe, "archive", [feeds[ROBOT_B_FRONT]],
                          lambda workspace: verify_archive(args, workspace, archive, tracks, clips), archive=archive)
    return {"live": live, "archive": archived, "probeExecutable": str(probe)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("build-dir", "output-dir"):
        parser.add_argument("--" + name, type=Path, required=True)
    for name in ("mediamtx", "ffmpeg", "ffprobe"):
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--archive-witness", type=Path, help="Reuse a complete camera_session_runtime_regression.py output")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--expected-revision")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--fixture-only", action="store_true", help="Verify four loopback publishers without running the editor")
    mode.add_argument("--archive-eof-only", action="store_true", help="Use an existing archive to verify exact EOF replay without live feeds")
    args = parser.parse_args()
    if args.archive_eof_only:
        if args.archive_witness is None:
            parser.error("--archive-eof-only requires --archive-witness")
    else:
        missing = [f"--{name}" for name in ("mediamtx", "ffmpeg", "ffprobe") if getattr(args, name) is None]
        if missing:
            parser.error(f"the following arguments are required: {', '.join(missing)}")
    args.build_dir = args.build_dir.resolve(strict=True)
    args.renderer = (args.build_dir / "VulkanSceneRenderer.exe").resolve(strict=True)
    for name in ["mediamtx", "ffmpeg", "ffprobe", "archive_witness", "probe_exe"]:
        path = getattr(args, name)
        if path is not None:
            setattr(args, name, path.resolve(strict=True))
    args.output_dir.mkdir(parents=True, exist_ok=True)
    args.output = Path(mkdtemp(prefix="camera-workspace-", dir=args.output_dir.resolve()))
    print(f"Native camera workspace evidence {args.output}", flush=True)
    archive, charts, tracks = recording_fixture(args)
    if args.archive_eof_only:
        def exact_eof(workspace):
            layout = workspace.setup()
            return {"layout": layout, **verify_archive_exact_eof(workspace, tracks[LATE_ID])}

        probe = args.probe_exe or build_probe(args.build_dir, args.output)
        report = {"archiveEof": run_editor(args, probe, "archive", (), exact_eof, archive=archive),
                  "probeExecutable": str(probe)}
    else:
        clips = make_live_clips(args, charts)
        with ExitStack() as stack:
            feeds = launch_feeds(stack, args, clips)
            if args.fixture_only:
                report = {"fixture": fixture_probe(feeds)}
            else:
                report = exercise_workspace(stack, args, archive, tracks, clips, feeds)
    write_json(args.output / "results.json", report)
    print("Native camera workspace regression passed", flush=True)


if __name__ == "__main__":
    main()

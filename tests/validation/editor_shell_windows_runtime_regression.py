#!/usr/bin/env python3
"""Exercise the native Windows docked Vulkan editor, local review video and layout persistence."""

import argparse
import json
import math
import os
from pathlib import Path
import re
import subprocess
from tempfile import mkdtemp
import time

from PIL import Image

from camera_workspace_windows_runtime_regression import working_set
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from editor_shell_fixture import prepare_shell_fixture
from keyboard_review_windows_runtime_regression import replace_once
from review_project_windows_runtime_regression import REPO, verify_validation
from review_scene_objects_windows_runtime_regression import fingerprint, require, write_json
from video_review_windows_runtime_regression import (
    PANEL, SEEK_FIELD, build_probe as video_probe, check_pixels, click, current, enter_text, expect_frame,
    open_clip, toggle_panel,
)


DOCK_ACTION = "Dock Video below Scene Controls"
SCENE_CONTROLS = "Scene Controls"
NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0)
KEYS = {"Ctrl": 0x11, "F2": 0x71, "O": 0x4F, "Z": 0x5A}

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
#include <string>
namespace editor_shell_test {
inline nlohmann::json selection, videoResources;
inline std::string status;
inline bool undoAvailable{}, redoAvailable{};
}
"""

WINDOW_OBSERVATION = r"""
      const auto* main = ImGui::GetMainViewport();
      const auto point = [main](ImVec2 value) { return nlohmann::json{value.x-main->Pos.x, value.y-main->Pos.y}; };
      nlohmann::json dock = nlohmann::json::object();
      for (const char* name : {"Scene Controls", "Video review"}) {
        const auto* panel = ImGui::FindWindowByName(name);
        if (!panel) continue;
        const auto* root = panel->DockNode;
        while (root && root->ParentNode) root = root->ParentNode;
        dock[name] = {{"id", panel->DockId}, {"root", root ? root->ID : 0},
            {"position", point(panel->Pos)}, {"size", {panel->Size.x, panel->Size.y}},
            {"clip", {point(panel->InnerClipRect.Min), point(panel->InnerClipRect.Max)}},
            {"active", panel->LastFrameActive == context->FrameCount && !panel->Hidden && !panel->Collapsed}};
        if (root) {
          if (const auto* central = ImGui::DockBuilderGetCentralNode(root->ID))
            dock["viewport"] = {point(central->Pos), point({central->Pos.x+central->Size.x, central->Pos.y+central->Size.y})};
        }
      }
      int framebufferWidth = 0, framebufferHeight = 0;
      glfwGetFramebufferSize(window, &framebufferWidth, &framebufferHeight);
      float scaleX = 0, scaleY = 0;
      glfwGetWindowContentScale(window, &scaleX, &scaleY);
      RECT nativeRect{};
      GetClientRect(glfwGetWin32Window(window), &nativeRect);
      const auto* modelDialog = ImGui::FindWindowByName("Open model");
      result["shell"] = {{"dock", std::move(dock)}, {"selection", editor_shell_test::selection},
          {"status", editor_shell_test::status}, {"undoAvailable", editor_shell_test::undoAvailable},
          {"redoAvailable", editor_shell_test::redoAvailable}, {"videoResources", editor_shell_test::videoResources},
          {"nativeVisible", IsWindowVisible(glfwGetWin32Window(window)) != FALSE},
          {"contentScale", {scaleX, scaleY}}, {"framebuffer", {framebufferWidth, framebufferHeight}},
          {"win32Client", {nativeRect.right-nativeRect.left, nativeRect.bottom-nativeRect.top}},
          {"imguiSize", {context->IO.DisplaySize.x, context->IO.DisplaySize.y}},
          {"imguiFramebufferScale", {context->IO.DisplayFramebufferScale.x, context->IO.DisplayFramebufferScale.y}},
          {"wantCaptureMouse", context->IO.WantCaptureMouse},
          {"modalOpen", modelDialog && modelDialog->LastFrameActive == context->FrameCount && !modelDialog->Hidden}};
"""

MOUSE_EDGE = r"""
    } else if (action_ == "hover" || action_ == "same-poll-click") {
      const auto position = command_->at("position").get<std::array<int, 2>>();
      const auto location = MAKELPARAM(position[0], position[1]);
      const auto origin = ImGui::GetMainViewport()->Pos;
      replayMousePosition = ImVec2(origin.x + position[0], origin.y + position[1]);
      if (frame_ == 0) {
        beforeCrossingCapturedMouse_ = ImGui::GetIO().WantCaptureMouse;
        SendMessageW(native, WM_MOUSEMOVE, 0, location);
        if (action_ == "same-poll-click") SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);
      } else if (frame_ == 1 && action_ == "same-poll-click") {
        SendMessageW(native, WM_LBUTTONUP, 0, location);
      }
"""

SELECTION_OBSERVATION = r"""
  editor_shell_test::selection = {{"graph", sceneGraph.identity()}, {"node", nullptr}, {"sourceNode", nullptr}};
  if (const auto* mesh = sceneGraph.getNode(selectedMeshNode)) {
    const auto* owner = sceneGraph.getNode(mesh->meshOwnerGraphNode);
    const auto* source = owner && owner->sourceNodeIndex >= 0 ? owner : mesh;
    editor_shell_test::selection["node"] = selectedMeshNode;
    editor_shell_test::selection["owner"] = mesh->meshOwnerGraphNode;
    editor_shell_test::selection["name"] = source->name;
    editor_shell_test::selection["sourceNode"] = source->sourceNodeIndex;
    editor_shell_test::selection["primitive"] = mesh->sourcePrimitiveIndex;
  }
"""

HIERARCHY_OBSERVATION = r"""
  if (row.hasChildren && !row.expanded && ImGui::IsItemVisible()) {
    auto& widgets = keyboard_review_test::nativeWidgets;
    auto& frame = keyboard_review_test::nativeWidgetsFrame;
    if (frame != ImGui::GetFrameCount()) { frame = ImGui::GetFrameCount(); widgets.clear(); }
    const auto viewport = ImGui::GetMainViewport()->Pos;
    const auto item = ImGui::GetItemRectMin();
    const float x = item.x - viewport.x + ImGui::GetTreeNodeToLabelSpacing() * 0.4f;
    const float y = (item.y + ImGui::GetItemRectMax().y) * 0.5f - viewport.y;
    widgets.insert_or_assign("Expand " + node->name, ImRect({x - 1.f, y - 1.f}, {x + 1.f, y + 1.f}));
  }
"""

RESOURCE_OBSERVATION = r"""
  const auto observeResources = [&] {
    std::size_t activeSlots{};
    VkDeviceSize allocationBytes{};
    uint64_t uploadedSerial{};
    bool cpuFrame{};
    if (videoReview_) {
      for (const auto& slot : videoReview_->slots) {
        if (!slot || !slot->descriptor) continue;
        ++activeSlots;
        allocationBytes += slot->allocationBytes;
        uploadedSerial = std::max(uploadedSerial, slot->uploadedSerial);
      }
      cpuFrame = bool(videoReview_->playback.snapshot().frame);
    }
    editor_shell_test::videoResources = {{"visible", visible}, {"slots", activeSlots}, {"gpuBytes", allocationBytes},
        {"uploadedSerial", uploadedSerial}, {"cpuFrame", cpuFrame}};
  };
  struct ObserveVideoResourcesOnExit {
    const decltype(observeResources)& observe;
    ~ObserveVideoResourcesOnExit() { observe(); }
  } observeOnExit{observeResources};
"""


def build_shell_probe(build, work):
    header = work / "editor_shell_observation.h"
    header.write_text(OBSERVATION, encoding="utf-8")
    include = f'#include "{header.as_posix()}"'
    common = f'#include "{(work / "video_review_common_observation.h").as_posix()}"'

    def keyboard(code):
        code = replace_once(code, common, common + "\n" + include)
        click_anchor = '    } else if (action_ == "click") {'
        code = replace_once(code, click_anchor, MOUSE_EDGE + click_anchor)
        code = replace_once(code, "      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);",
                            "      SendMessageW(native, WM_MOUSEMOVE, 0, location);\n"
                            "      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);")
        code = replace_once(code, '    if (action_ == "keys" && frame_ < 2) return;',
                            '    if (action_ == "same-poll-click" && frame_ < 2) return;\n'
                            '    if (action_ == "hover" && frame_ < 2) return;\n'
                            '    if (action_ == "keys" && frame_ < 2) return;')
        code = replace_once(code, '    replayMousePosition.reset();\n', '')
        code = replace_once(code, '  std::array<bool, 256> keys_{};',
                            '  bool beforeCrossingCapturedMouse_{};\n  std::array<bool, 256> keys_{};')
        code = replace_once(code, '      result["frame"] = context->FrameCount;',
                            '      if (action_ == "same-poll-click") result["beforeCrossingCapturedMouse"] = beforeCrossingCapturedMouse_;\n'
                            '      result["frame"] = context->FrameCount;')
        code = replace_once(code, '      renderer.requestScreenshot(command_->at("path").get<std::string>());',
                            '      renderer.requestScreenshot(command_->at("path").get<std::string>(), command_->value("viewportOnly", false));')
        return replace_once(code, '      result["frame"] = context->FrameCount;',
                            WINDOW_OBSERVATION + '      result["frame"] = context->FrameCount;')

    def gui(code):
        code = replace_once(code, common, common + "\n" + include)
        anchor = "  if (row.hasChildren && open != row.expanded)"
        code = replace_once(code, anchor, HIERARCHY_OBSERVATION + anchor)
        anchor = '  const bool controlsVisible = ImGui::Begin("Scene Controls", &*sceneControlsVisible_,'
        code = replace_once(code, anchor, SELECTION_OBSERVATION + anchor)
        anchor = '    const char* status = statusMessage_.empty() ? "Ready" : statusMessage_.c_str();'
        code = replace_once(code, anchor, anchor + '\n    editor_shell_test::status = status;\n'
                            '    editor_shell_test::undoAvailable = canUndoEdit_;\n'
                            '    editor_shell_test::redoAvailable = canRedoEdit_;')
        for expression, label in [
            ('ImGui::MenuItem("Dock Video below Scene Controls", nullptr, false, videoPlayer_.visible())', f'"{DOCK_ACTION}"'),
            ('ImGui::MenuItem("Scene hierarchy")', '"Show Scene Hierarchy"'),
            ('ImGui::TreeNode("Scene Hierarchy")', '"Scene Hierarchy"'),
            ('ImGui::SmallButton("Focus##SceneHierarchyFocus")', 'std::string("Focus ") + node->name'),
        ]:
            code = replace_once(code, expression, f'keyboard_review_test::ObserveNativeWidget({label}, {expression})')
        return code

    renderer = REPO / "src/renderer/core/RendererFrontendVideoReview.cpp"
    imgui_config = re.search(r"^imgui_DIR:[^=]+=(.+)$", (build / "CMakeCache.txt").read_text(encoding="utf-8"), re.M)
    require(imgui_config, "The release CMake cache does not identify the linked ImGui package")
    backend_include = Path(imgui_config[1]).resolve(strict=True).parents[1] / "include" / "imgui_impl_vulkan.h"
    preview = work / "VideoFramePreview.h"
    preview_code = renderer.with_name(preview.name).read_text(encoding="utf-8")
    preview.write_text(replace_once(preview_code, "#include <imgui_impl_vulkan.h>", f'#include "{backend_include.as_posix()}"'),
                       encoding="utf-8")
    source = replace_once(renderer.read_text(encoding="utf-8"), '#include "VideoFramePreview.h"',
                          f'#include "{preview.as_posix()}"\n{include}')
    anchor = "  const bool visible = gui.videoPlayerVisible();"
    source = replace_once(source, anchor, anchor + RESOURCE_OBSERVATION)
    return video_probe(build, work, keyboard_probe=keyboard, gui_probe=gui, extra_sources=[
        (renderer, source, "src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontendVideoReview.cpp.obj"),
    ])


def keyboard(editor, *keys):
    return editor.keyboard("keys", keys=[KEYS[key] for key in keys])


def ui(editor):
    return editor.keyboard("wait", frames=2)


def docked_side_by_side(state):
    dock = state.get("shell", {}).get("dock", {})
    if not all(name in dock for name in (SCENE_CONTROLS, PANEL, "viewport")):
        return False
    inspector, video = dock[SCENE_CONTROLS], dock[PANEL]
    ix, iy = inspector["position"]
    vx, vy = video["position"]
    return (inspector["id"] and video["id"] and inspector["id"] != video["id"] and inspector["root"] == video["root"]
            and inspector["active"] and video["active"] and ix >= dock["viewport"][1][0] - 3 and abs(ix - vx) <= 3
            and iy + inspector["size"][1] <= vy + 3)


def wait_docking(editor):
    def match():
        state = ui(editor)
        return state if docked_side_by_side(state) else None
    return editor.wait("actual video and inspector active in separate neighboring docks", match, timeout=20)


def wait_extent(editor, requested):
    def find():
        state = ui(editor)
        shell = state.get("shell", {})
        if not shell.get("nativeVisible") or tuple(state["nativeClientSize"]) != tuple(requested):
            return None
        if any(value <= 0 for value in [*shell["framebuffer"], *shell["contentScale"], *shell["imguiFramebufferScale"]]):
            return None
        for answer, scale, size in zip(shell["framebuffer"], shell["imguiFramebufferScale"], shell["imguiSize"], strict=True):
            if abs(answer - scale * size) > 2:
                return None
        return state
    data = editor.wait(f"visible GLFW/Win32 and ImGui resize to {requested}", find, timeout=20)
    shell = data["shell"]
    require(shell["win32Client"] == shell["framebuffer"], "The native Win32 framebuffer did not match its physical client bounds")
    require(data["nativeDpi"] >= 96 and all(value >= 1 for value in shell["contentScale"]), "Windows reported invalid DPI scaling")
    require(abs(data["styleScale"] - data["nativeDpi"] / 96.0) < .15, "ImGui style did not track the native monitor scale")
    return data


def get_capture(editor, name, *, viewport=False):
    path = editor.work / (name + ".png")
    start = time.monotonic()
    editor.keyboard("screenshot", path=str(path), viewportOnly=viewport)
    metadata = path.with_suffix(".png.capture.json")
    editor.wait(name, lambda: path.is_file() and metadata.is_file(), timeout=20)
    receipt = json.loads(metadata.read_bytes())
    require(receipt["includesUi"] is (not viewport) and receipt["source"] == ("viewport" if viewport else "window"),
            "Native screenshot receipt did not match the requested UI policy")
    return path, time.monotonic() - start


def center_in_viewport(image, state, color):
    central = state["shell"]["dock"]["viewport"]
    sx, sy = image.width / state["nativeClientSize"][0], image.height / state["nativeClientSize"][1]
    lo, hi = [[round(point[0] * sx), round(point[1] * sy)] for point in central]
    viewport = image.crop((*lo, *hi)).convert("RGB")
    candidates = {
        "cyan": lambda r, g, b: b >= 100 and b > g + 16 and g > r + 26,
        "amber": lambda r, g, b: r >= 110 and r > g + 25 and g > b + 22,
        "magenta": lambda r, g, b: r >= 85 and b >= 85 and r > g + 35 and b > g + 35,
    }
    pixels = viewport.get_flattened_data() if hasattr(viewport, "get_flattened_data") else viewport.getdata()
    matches = [index for index, rgb in enumerate(pixels) if candidates[color](*rgb)]
    require(len(matches) > 200, f"The real Vulkan viewport is missing its {color} occurrence")
    xs = [index % viewport.width for index in matches]
    ys = [index // viewport.width for index in matches]
    x, y = sum(xs) / len(xs) + lo[0], sum(ys) / len(ys) + lo[1]
    require(candidates[color](*image.convert("RGB").getpixel((round(x), round(y)))), f"{color} centroid missed its own mesh")
    return [round(x / sx), round(y / sy)]


def video_patch_positions(state, manifest):
    top_left, top_right, _, bottom_left = state["videoQuad"]
    result = []
    for patch in manifest["palette"]:
        u, v = (patch["x"] + .5) / manifest["width"], (patch["y"] + .5) / manifest["height"]
        position = [top_left[axis] + (top_right[axis] - top_left[axis]) * u + (bottom_left[axis] - top_left[axis]) * v
                    for axis in (0, 1)]
        result.append((position, patch["rgb"]))
    return result


def preview_visible(state):
    clip = state["shell"]["dock"][PANEL]["clip"]
    return all(all(clip[0][axis] - 1 <= position[axis] <= clip[1][axis] + 1 for axis in (0, 1))
               for position in state["videoQuad"])


def scroll_video(editor, state, steps):
    lo, hi = state["shell"]["dock"][PANEL]["clip"]
    position = [round((low + high) / 2) for low, high in zip(lo, hi, strict=True)]
    editor.keyboard("hover", position=position)
    editor.keyboard("wheel", position=position, delta=steps)
    return ui(editor)


def show_video_controls(editor, label):
    state = ui(editor)
    for _ in range(3):
        if label in state.get("nativeWidgets", {}):
            return
        state = scroll_video(editor, state, -3)
    raise AssertionError(f"Could not reach {label!r} with the native video panel scrollbar")


def show_preview(editor, state):
    for _ in range(3):
        if preview_visible(state):
            return state
        state = scroll_video(editor, state, 5)
    raise AssertionError(f"Video review preview is outside the actual panel clip: {state['videoQuad']}")


def seek_video(editor, clip, index):
    requested = clip["frames"][index]["pts"]
    show_video_controls(editor, SEEK_FIELD)
    enter_text(editor, SEEK_FIELD, requested)
    return expect_frame(editor, clip, index, requested=requested)


def wait_pick(editor, source_node, name):
    def selected():
        value = ui(editor)["shell"]["selection"]
        return value if value.get("sourceNode") == source_node and value.get("name") == name else None
    result = editor.wait(f"native authored occurrence {source_node} selected", selected, timeout=12)
    require(result["primitive"] == 0 and result["node"] is not None, "Selection did not come from the rendered primitive")
    return result


def pick(editor, position, source_node, name):
    start = time.monotonic()
    editor.keyboard("click", position=position)
    result = wait_pick(editor, source_node, name)
    return result, time.monotonic() - start


def read_model_pixels(editor, name, state, *, color):
    path, elapsed = get_capture(editor, name, viewport=True)
    with Image.open(path) as image:
        require(list(image.size) == state["shell"]["framebuffer"], f"Renderer output did not follow native framebuffer size: {image.size}")
        position = center_in_viewport(image, state, color)
    return position, str(path), elapsed


def rename_and_undo(editor, fixture, original):
    click(editor, "View menu")
    click(editor, "Show Scene Hierarchy")
    if "Expand Scene Root" in ui(editor).get("nativeWidgets", {}):
        click(editor, "Expand Scene Root")
    click(editor, f"Focus {fixture['initialName']}")
    focused = editor.wait("native focus status matches the selected scene node", lambda:
                          (state := ui(editor)["shell"])["status"] == f"Focused scene node {original['owner']}" and state)
    authored = focused["selection"]
    require(authored["node"] == original["owner"] and all(authored[key] == original[key] for key in ("graph", "sourceNode", "name")),
            "Focusing the inspector did not select the owner of the picked primitive")
    keyboard(editor, "F2")
    editor.wait("F2 focused the native inline name field", lambda: ui(editor)["wantTextInput"])
    keyboard(editor, "Ctrl", "O")
    typing = ui(editor)
    require(typing["wantTextInput"] and not typing["shell"]["modalOpen"], "A global shortcut stole the active name field")
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text=fixture["editedName"])
    editor.keys("Enter")
    changed = editor.wait("inline edit submitted to the host undo history", lambda:
                          (state := ui(editor)["shell"])["selection"].get("name") == fixture["editedName"]
                          and state["undoAvailable"] and state)
    require({**changed["selection"], "name": authored["name"]} == authored, "Renaming reminted the selected host occurrence")
    keyboard(editor, "Ctrl", "Z")
    restored = editor.wait("host undo restored the selected occurrence name", lambda:
                           (state := ui(editor)["shell"])["selection"] == authored and state["redoAvailable"] and state)
    require(changed["status"] == "Renamed scene node" and restored["status"].startswith("Undid "),
            "Native status did not acknowledge both rename and undo")
    return {"focusStatus": focused["status"], "renameStatus": changed["status"], "undoStatus": restored["status"],
            "keyboardName": changed["selection"]["name"], "restoredName": restored["selection"]["name"]}


def verify_panel_ownership(editor, fixture, state, color_pick, control_pick):
    before, initial_seconds = pick(editor, color_pick, fixture["sourceNode"], fixture["initialName"])
    hover = editor.keyboard("hover", position=control_pick)["shell"]
    require(not hover["wantCaptureMouse"], "The viewport hover inexplicably belonged to an overlay")
    anchor, _ = video_patch_positions(state, fixture["videoFixture"])[0]
    target = [round(axis) for axis in anchor]
    crossed = editor.keyboard("same-poll-click", position=target)
    require(not crossed["beforeCrossingCapturedMouse"], "The previous poll did not exercise viewport mouse ownership")
    require(crossed["shell"]["selection"] == before, "A same-poll viewport-to-video click converted to a scene pick")
    hover = editor.keyboard("hover", position=target)["shell"]
    require(hover["wantCaptureMouse"], "The docked video did not take ownership of its own mouse region")
    started = time.monotonic()
    crossed = editor.keyboard("same-poll-click", position=control_pick)
    require(crossed["beforeCrossingCapturedMouse"], "The previous poll did not exercise ImGui ownership")
    other = wait_pick(editor, fixture["controlNode"], fixture["controlName"])
    seconds = time.monotonic() - started
    require(other["graph"] == before["graph"] and other["node"] != before["node"], "Viewport crossing failed to select the distinct occurrence")
    restored, _ = pick(editor, color_pick, fixture["sourceNode"], fixture["initialName"])
    require(restored == before, "The editor did not return to the same primary source occurrence")
    return restored, {"initialPickSeconds": initial_seconds, "samePollVideoToViewportSeconds": seconds,
                      "viewportToVideoKeptSelection": before, "videoToViewportSelection": other}


def verify_viewport_and_window_png(editor, state, fixture, clip, frame_index, color):
    manifest = fixture["videoFixture"]
    before = check_pixels(editor, state, manifest, clip["frames"][frame_index], "editor-with-local-video")
    window_path = Path(before["image"])
    viewport_path, elapsed = get_capture(editor, "viewport-without-video", viewport=True)
    with Image.open(window_path) as screenshot, Image.open(viewport_path) as viewport:
        require(screenshot.size == viewport.size, "Native UI and viewport capture paths used different framebuffer bounds")
        x, y = center_in_viewport(viewport, state, color)
        sx, sy = viewport.width / state["nativeClientSize"][0], viewport.height / state["nativeClientSize"][1]
        # Editor navigation overlays may obscure some mesh pixels. Compare interior samples away from the gizmo.
        for dx, dy in ((0, 0), (-35, 18), (30, 42)):
            coordinate = (round((x + dx) * sx), round((y + dy) * sy))
            require(screenshot.getpixel(coordinate)[:3] == viewport.getpixel(coordinate)[:3],
                    "UI composition changed an unobstructed scene sample")
        for (x, y), rgb in video_patch_positions(state, manifest)[:3]:
            pixel = viewport.getpixel((round(x * sx), round(y * sy)))[:3]
            require(max(abs(a - b) for a, b in zip(pixel, rgb, strict=True)) > 30, "A local review video patch entered the viewport-only PNG")
    return {"editor": before, "viewport": str(viewport_path), "viewportReadbackSeconds": elapsed}


def close_and_reopen_video(editor, video_path, clip):
    prior = ui(editor)["shell"]["videoResources"]
    require(prior["slots"] > 0 and prior["gpuBytes"] > 0 and prior["uploadedSerial"] > 0 and prior["cpuFrame"],
            "The video did not have real staged, uploaded Vulkan resources")
    toggle_panel(editor)

    def released():
        state = ui(editor)
        resources = state.get("shell", {}).get("videoResources") or {}
        return (state if "video" not in state and resources.get("visible") is False
                and resources["slots"] == resources["gpuBytes"] == 0 and not resources["cpuFrame"] else None)
    closed = editor.wait("closing Video review retired GPU slots and decoded CPU frame", released)
    toggle_panel(editor)
    wait_docking(editor)
    opened = current(editor, "reopened Video review without retaining an old image", lambda video: video["pts"] is None)
    require("videoQuad" not in opened and opened["shell"]["videoResources"]["gpuBytes"] == 0,
            "The reopened panel displayed the previous decoded video image")
    open_clip(editor, video_path)
    visible, _ = expect_frame(editor, clip, 0)
    require(visible["shell"]["videoResources"]["gpuBytes"] > 0, "Video texture was not recreated after reopening the panel")
    return {"previous": prior, "closed": closed["shell"]["videoResources"], "reopened": visible["shell"]["videoResources"]}


def resize_visible_editor(editor, fixture, clip, frame_index, color):
    records = []
    requested_pts = clip["frames"][frame_index]["pts"]
    for index, size in enumerate(fixture["resizes"], start=1):
        started = time.monotonic()
        editor.keyboard("window-size", size=size)
        frame = wait_extent(editor, size)
        wait_docking(editor)
        ready, _ = expect_frame(editor, clip, frame_index, requested=requested_pts)
        visible = time.monotonic() - started
        _, screenshot, capture_seconds = read_model_pixels(editor, f"resize-{index}-viewport", ready, color=color)
        shell = ready["shell"]
        records.append({"requestedClient": size, "reportedClient": frame["nativeClientSize"],
                        "framebuffer": shell["framebuffer"], "imguiFramebufferScale": shell["imguiFramebufferScale"],
                        "nativeDpi": ready["nativeDpi"], "videoPts": ready["video"]["pts"],
                        "resizedInSeconds": visible, "captureSeconds": capture_seconds, "viewportPng": screenshot,
                        **working_set(editor.process)})
    return records


def replace_model(editor, path, previous_identity):
    start = time.monotonic()
    keyboard(editor, "Ctrl", "O")
    editor.wait("Ctrl+O opened the native model path dialog", lambda:
                (state := ui(editor))["shell"]["modalOpen"] and state["wantTextInput"])
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text=str(path))
    editor.keys("Enter")
    editor.wait("replacement model created a different scene graph", lambda:
                (state := ui(editor))["shell"]["selection"]["graph"] != previous_identity and state)
    return time.monotonic() - start


def saved_dock_ids(path):
    text = path.read_text(encoding="utf-8")
    ids = {}
    for name in (SCENE_CONTROLS, PANEL):
        block = re.search(rf"^\[Window\]\[{re.escape(name)}\]\n([^\[]+)", text, re.M)
        require(block, f"The independent INI did not contain the {name} panel")
        match = re.search(r"^DockId=(0x[0-9A-Fa-f]+)", block[1], re.M)
        require(match, f"The independent INI did not save docking for {name}")
        ids[name] = int(match[1], 16)
    require(ids[SCENE_CONTROLS] != ids[PANEL], "The independent INI saved both windows as stacked tabs")
    return ids


def environment(work, *, ffmpeg_bin=None):
    settings = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
                "VK_LOADER_LAYERS_DISABLE": "~implicit~", "CONTAINER_VIDEO_DECODE": "software"}
    if ffmpeg_bin:
        settings["PATH"] = str(ffmpeg_bin) + os.pathsep + settings["PATH"]
    return settings


def shell_flags(work, fixture):
    return ["--validation", "--width", str(fixture["windowSize"][0]), "--height", str(fixture["windowSize"][1]),
            "--msaa", "1", "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
            "--render-technique", "deferred-raster", "--sky", "plain", "--asset-cache-dir", str(work / "cache"),
            "--camera-position", *map(str, fixture["cameraPosition"]), "--camera-target", "0", "0", "0", "--camera-fov", "43"]


def run_editor(probe, work, name, layout, model, fixture, env, operation):
    options = [*shell_flags(work, fixture), "--editor-layout", str(layout), "--model", str(model),
               "--review-recovery-dir", str(work / (name + "-recovery"))]
    editor = CaptureEditor(probe, work / name, env, options)
    try:
        result = operation(editor)
        editor.close()
        verify_validation(editor.log)
        require(not (editor.work / "imgui.ini").exists(), "Dedicated editor layout wrote a legacy CWD INI")
        return result
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def check_headless(renderer, work, model, fixture, env):
    folder = work / "headless"
    folder.mkdir()
    image = folder / "independent-headless-viewport.png"
    options = [*shell_flags(work, fixture), "--hidden", "--no-ui", "--model", str(model),
               "--review-recovery-dir", str(work / "headless-recovery"),
               "--warmup-frames", "3", "--capture-frame", "4", "--screenshot-viewport", "--screenshot", str(image)]
    start = time.monotonic()
    log = folder / "renderer.log"
    with log.open("wb") as stream:
        result = subprocess.run([renderer, *options], cwd=folder, env=env, stdout=stream, stderr=subprocess.STDOUT,
                                timeout=120, creationflags=NO_WINDOW)
    require(result.returncode == 0 and image.is_file(), f"Native headless render failed: {log}")
    verify_validation(log)
    receipt = json.loads(image.with_suffix(".png.capture.json").read_bytes())
    require(receipt["source"] == "viewport" and receipt["includesUi"] is False and not (folder / "imgui.ini").exists(),
            "Headless renderer used the editor UI or layout")
    with Image.open(image) as rendered:
        width, height = rendered.size
        state = {"nativeClientSize": [width, height], "shell": {"dock": {"viewport": [[0, 0], [width, height]]}}}
        center_in_viewport(rendered, state, "amber")
    return {"screenshot": str(image), "seconds": time.monotonic() - start, "capture": receipt}


def build_evidence(editor):
    path = editor.work / "editor-shell.telemetry.json"
    editor.keyboard("telemetry", path=str(path))
    editor.wait("native renderer telemetry", path.is_file)
    data = json.loads(path.read_bytes())
    return {key: data[key] for key in ("build", "gpu") if key in data}


def exercise(probe, shipping, work, fixture_root, fixture, env, expected_revision):
    layout = work / "editor-layout.ini"
    initial = fixture_root / fixture["initialModel"]
    replacement = fixture_root / fixture["replacementModel"]
    video_path = fixture_root / fixture["video"]
    clip = fixture["videoFixture"]["clips"]["mp4"]
    active_frame = fixture["seekFrame"]

    def author(editor):
        launch = time.monotonic()
        baseline = wait_extent(editor, fixture["windowSize"])
        toggle_panel(editor)
        click(editor, "View menu")
        click(editor, DOCK_ACTION)
        wait_docking(editor)
        setup_seconds = time.monotonic() - launch
        started = time.monotonic()
        open_clip(editor, video_path)
        first_state, frame = expect_frame(editor, clip, 0)
        require(preview_visible(first_state), "Default docked playback hid the preview below its own panel")
        default_preview = check_pixels(editor, first_state, fixture["videoFixture"], frame, "default-video-preview")
        state, _ = seek_video(editor, clip, active_frame)
        state = show_preview(editor, state)
        open_seconds = time.monotonic() - started
        initial_pick, initial_png, readback_seconds = read_model_pixels(editor, "initial-viewport", state, color="cyan")
        with Image.open(initial_png) as image:
            control_pick = center_in_viewport(image, state, "magenta")
        selected, ownership = verify_panel_ownership(editor, fixture, state, initial_pick, control_pick)

        started = time.monotonic()
        show_video_controls(editor, "Next frame")
        click(editor, "Next frame")
        advanced, _ = expect_frame(editor, clip, active_frame + 1)
        step_seconds = time.monotonic() - started
        require(advanced["shell"]["selection"] == selected, "Using the docked video controls changed viewport selection")
        names = rename_and_undo(editor, fixture, selected)
        seek_video(editor, clip, active_frame + 1)
        resizes = resize_visible_editor(editor, fixture, clip, active_frame + 1, "cyan")

        replacement_seconds = replace_model(editor, replacement, selected["graph"])
        state, _ = expect_frame(editor, clip, active_frame + 1, requested=clip["frames"][active_frame + 1]["pts"])
        replacement_pick, replacement_png, _ = read_model_pixels(editor, "replacement-viewport", state, color="amber")
        replaced, _ = pick(editor, replacement_pick, fixture["sourceNode"], fixture["replacementName"])
        require(replaced["graph"] != selected["graph"], "The new mesh reused the old scene graph selection identity")
        visible = show_preview(editor, ui(editor))
        screenshots = verify_viewport_and_window_png(editor, visible, fixture, clip, active_frame + 1, "amber")
        usage = [{"phase": "videoOpen", **working_set(editor.process)}]
        resources = close_and_reopen_video(editor, video_path, clip)
        usage.append({"phase": "videoReopened", **working_set(editor.process)})
        settled = wait_docking(editor)
        result = build_evidence(editor)
        if expected_revision:
            require(result["build"]["revision"] == expected_revision, "The private editor does not match the requested source revision")
        return {**result, "initialSelection": selected, "replacementSelection": replaced, "nativeDpi": baseline["nativeDpi"],
                "initialFramebuffer": baseline["shell"]["framebuffer"], "initialScale": baseline["styleScale"],
                "initialViewportPng": initial_png, "replacementViewportPng": replacement_png, "pointerOwnership": ownership,
                "renameUndo": names, "resizes": resizes, "defaultVideoPreview": default_preview,
                "captureComparison": screenshots, "videoResources": resources,
                "savedDockState": settled["shell"]["dock"], "processMemory": usage,
                "seconds": {"initialSetup": setup_seconds, "videoOpenSeek": open_seconds,
                            "videoStep": step_seconds, "initialReadback": readback_seconds, "modelReplace": replacement_seconds}}

    result = run_editor(probe, work, "editor", layout, initial, fixture, env, author)
    ids = saved_dock_ids(layout)
    require(all(result["savedDockState"][name]["id"] == dock for name, dock in ids.items()),
            "The saved INI did not contain the observed native dock identities")
    ini_text = layout.read_text(encoding="utf-8")
    require(all(asset.name not in ini_text for asset in (initial, replacement, video_path)),
            "The independent editor layout retained a model or movie path")

    def reopen(editor):
        wait_extent(editor, fixture["windowSize"])
        toggle_panel(editor)
        reopened = wait_docking(editor)
        for name, dock in ids.items():
            current_panel = reopened["shell"]["dock"][name]
            saved_panel = result["savedDockState"][name]
            require(current_panel["id"] == dock and math.dist(current_panel["position"], saved_panel["position"]) <= 4
                    and math.dist(current_panel["size"], saved_panel["size"]) <= 4,
                    f"Fresh process did not restore the {name} panel from the independent INI")
        require("videoQuad" not in reopened and reopened["shell"]["videoResources"]["gpuBytes"] == 0,
                "Dock layout retained video textures across a process restart")
        open_clip(editor, video_path)
        visible, frame = seek_video(editor, clip, active_frame)
        visible = show_preview(editor, visible)
        position, _, _ = read_model_pixels(editor, "reopened-viewport", visible, color="amber")
        restored, _ = pick(editor, position, fixture["sourceNode"], fixture["replacementName"])
        return {"dock": reopened["shell"]["dock"], "selection": restored,
                "video": check_pixels(editor, visible, fixture["videoFixture"], frame, "reopened-editor-video")}

    result["reopened"] = run_editor(probe, work, "reopened", layout, replacement, fixture, env, reopen)
    result["editorLayout"] = {"path": str(layout), "dockIds": ids}
    result["headless"] = check_headless(shipping, work, replacement, fixture, env)
    for name, digest in fixture["files"].items():
        require(fingerprint(fixture_root / name) == digest, f"The independent editor work modified source asset {name}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--fixtures", type=Path, help="Use a prepared editor shell fixture directory.")
    inputs.add_argument("--video-fixture", type=Path, help="Prepare a shell fixture from the numbered video fixture directory.")
    parser.add_argument("--ffmpeg-bin", type=Path, help="Prepend the directory containing the optional runtime DLLs.")
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private test executable.")
    parser.add_argument("--expected-revision", help="Require the native renderer to report this source revision.")
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="editor-shell-windows-", dir=args.output_dir.resolve()))
    print(f"Native Windows editor shell evidence {work}", flush=True)
    if args.fixtures:
        fixture_root = args.fixtures.resolve(strict=True)
        fixture = json.loads((fixture_root / "editor-shell-fixture.json").read_bytes())
    else:
        fixture_root = work / "fixtures"
        fixture = prepare_shell_fixture(fixture_root, args.video_fixture.resolve(strict=True))
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = environment(work, ffmpeg_bin=args.ffmpeg_bin.resolve(strict=True) if args.ffmpeg_bin else None)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_shell_probe(build, work)
    result = exercise(probe, build / "VulkanSceneRenderer.exe", work, fixture_root, fixture, env, args.expected_revision)
    write_json(work / "results.json", result)
    print("Windows native docked editor shell regression passed", flush=True)


if __name__ == "__main__":
    main()

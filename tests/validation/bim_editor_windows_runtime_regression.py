"""Exercise native Windows BIM review, precise picking, and workspace persistence."""

import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
from tempfile import mkdtemp
import time

import numpy as np
from PIL import Image

from bim_editor_qualification_fixture import (
    B_VERTICES as VERTICES, CAMERA_FOV, CAMERA_POSITION as CAMERA, CAMERA_TARGET as TARGET,
    GUID_A as ANCHOR_A, GUID_B as ANCHOR_B, MODEL, WINDOW_SIZE as SIZE,
)
from camera_workspace_windows_runtime_regression import working_set
from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja
from review_scene_objects_windows_runtime_regression import require, write_json
from video_review_windows_runtime_regression import click


CENTERS = {ANCHOR_A: (1, 1, -2), ANCHOR_B: (4, 1, -2)}

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace bim_editor_test {
inline nlohmann::json browser, measurement;
}
"""

WINDOW_OBSERVATION = r"""
      const auto* main = ImGui::GetMainViewport();
      const auto point = [main](ImVec2 value) { return nlohmann::json{value.x-main->Pos.x, value.y-main->Pos.y}; };
      nlohmann::json dock = nlohmann::json::object();
      for (const char* name : {"Scene Controls", "Measurements"}) {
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
      RECT nativeRect{};
      GetClientRect(glfwGetWin32Window(window), &nativeRect);
      result["bimEditor"] = {{"dock", std::move(dock)}, {"browser", bim_editor_test::browser},
          {"measurement", bim_editor_test::measurement}, {"capturingMouse", context->IO.WantCaptureMouse},
          {"framebuffer", {framebufferWidth, framebufferHeight}},
          {"win32Client", {nativeRect.right-nativeRect.left, nativeRect.bottom-nativeRect.top}},
          {"imguiSize", {context->IO.DisplaySize.x, context->IO.DisplaySize.y}},
          {"imguiFramebufferScale", {context->IO.DisplayFramebufferScale.x, context->IO.DisplayFramebufferScale.y}},
          {"nativeVisible", IsWindowVisible(glfwGetWin32Window(window)) != FALSE}};
      if (action_ == "frame-series") result["frameMilliseconds"] = frameMilliseconds_;
"""

EXTRA_MOUSE = r"""
    } else if (action_ == "hover" || action_ == "drag") {
      const auto start = command_->at("position").get<std::array<int, 2>>();
      const auto origin = ImGui::GetMainViewport()->Pos;
      auto x = start[0], y = start[1];
      if (action_ == "drag") {
        const auto end = command_->at("end").get<std::array<int, 2>>();
        const int advance = std::clamp(static_cast<int>(frame_) - 1, 0, 5);
        x += (end[0] - x) * advance / 5;
        y += (end[1] - y) * advance / 5;
      }
      const auto location = MAKELPARAM(x, y);
      replayMousePosition = ImVec2(origin.x + x, origin.y + y);
      SendMessageW(native, WM_MOUSEMOVE, frame_ > 1 && frame_ <= 6 && action_ == "drag" ? MK_LBUTTON : 0, location);
      if (action_ == "drag" && frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);
      if (action_ == "drag" && frame_ == 7) SendMessageW(native, WM_LBUTTONUP, 0, location);
"""

BROWSER_OBSERVATION = r"""
  bim_editor_test::browser = {{"selection", inspection.hasSelection ? inspection.guid : std::string{}},
      {"rows", nlohmann::json::object()}, {"keyboardResult", nullptr}};
"""

ROW_OBSERVATION = r"""
        keyboard_review_test::ObserveNativeWidget("BIM row " + std::string(element.guid), false);
        if (ImGui::IsItemVisible())
          bim_editor_test::browser["rows"][element.guid] = {{"name", element.displayName},
              {"selected", inspection.hasSelection && inspection.selectedObjectIndex == element.objectIndex}};
"""

MEASUREMENT_OBSERVATION = r"""
  bim_editor_test::measurement = {{"candidate", nullptr}, {"snap", MeasurementSnapLabel(measureSnapMode())},
      {"count", measurementPoints_.size()}, {"saved", nullptr}};
  if (measurementCandidate_) {
    const auto& item = *measurementCandidate_;
    bim_editor_test::measurement["candidate"] = {{"kind", MeasurementSnapLabel(item.kind)},
        {"world", {item.worldPosition.x, item.worldPosition.y, item.worldPosition.z}},
        {"occurrence", item.occurrenceLabel},
        {"guid", item.annotationSource ? item.annotationSource->object.ifcGuid : std::string{}}};
  }
"""

SAVED_OBSERVATION = r"""
    if (selectedMeasurement_ == index) {
      auto anchors = nlohmann::json::array();
      for (const auto& anchor : record.anchors) {
        anchors.push_back({{"point", anchor.worldPosition}, {"geometry", anchor.fromGeometry},
            {"guid", anchor.source ? anchor.source->object.ifcGuid : std::string{}},
            {"snap", MeasurementSnapLabel(static_cast<renderer::MeasurementSnapKind>(anchor.snapKind))}});
      }
      bim_editor_test::measurement["saved"] = {{"id", record.id}, {"value", record.canonicalValue}, {"anchors", std::move(anchors)}};
    }
"""


def build_probe(build, work):
    ninja = release_ninja(build)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    imgui = re.search(r"^imgui_DIR:[^=]+=(.+)$", cache, re.M)
    require(imgui, "The release CMake cache does not identify its linked ImGui package")
    headers = Path(imgui[1]).resolve(strict=True).parents[1] / "include"

    def docking_headers(code):
        for header in ("imgui.h", "imgui_internal.h", "imgui_stdlib.h", "imgui_impl_glfw.h", "imgui_impl_vulkan.h"):
            code = code.replace(f"#include <{header}>", f'#include "{(headers / header).as_posix()}"')
        return code

    observer, common, probe = (work / name for name in ("bim_editor_observation.h", "keyboard_observation.h", "keyboard_probe.h"))
    observer.write_text(OBSERVATION, encoding="utf-8")
    common.write_text(docking_headers(OBSERVATION_HEADER.read_text(encoding="utf-8")), encoding="utf-8")
    injected = f'#include "{common.as_posix()}"\n#include "{observer.as_posix()}"'
    keys = replace_once(PROBE_HEADER.read_text(encoding="utf-8"), '#include "windows_keyboard_review_observation.h"', injected)
    keys = replace_once(keys, '    } else if (action_ == "click") {', EXTRA_MOUSE + '    } else if (action_ == "click") {')
    keys = replace_once(keys, '      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);',
                        '      SendMessageW(native, WM_MOUSEMOVE, 0, location);\n'
                        '      if (frame_ == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);')
    keys = replace_once(keys, '    if (scan & 0xff00u) parameters |= 1u << 24u;',
                        '    if ((scan & 0xff00u) || (key >= VK_PRIOR && key <= VK_DOWN) || key == VK_INSERT || key == VK_DELETE)\n'
                        '      parameters |= 1u << 24u;')
    keys = replace_once(keys, '    replayMousePosition.reset();\n', '')
    keys = replace_once(keys, '      renderer.requestScreenshot(command_->at("path").get<std::string>());',
                        '      renderer.requestScreenshot(command_->at("path").get<std::string>(), command_->value("viewportOnly", false));')
    keys = replace_once(keys, '  void afterFrame(GLFWwindow *window, container::renderer::RendererFrontend &renderer) {',
                        '  void afterFrame(GLFWwindow *window, container::renderer::RendererFrontend &renderer, float dt) {')
    keys = replace_once(keys, '    ++frame_;\n    if (action_ == "keys"',
                        '    ++frame_;\n'
                        '    if (action_ == "hover" && frame_ < 3) return;\n'
                        '    if (action_ == "drag" && frame_ < 9) return;\n'
                        '    if (action_ == "frame-series") {\n'
                        '      if (frame_ == 1) frameMilliseconds_.clear();\n'
                        '      else frameMilliseconds_.push_back(dt * 1000.f);\n'
                        '      if (frame_ <= command_->value("count", 120u)) return;\n'
                        '    }\n'
                        '    if (action_ == "keys"')
    keys = replace_once(keys, '      result["frame"] = context->FrameCount;', WINDOW_OBSERVATION + '      result["frame"] = context->FrameCount;')
    keys = replace_once(keys, '  std::array<bool, 256> keys_{};', '  std::vector<float> frameMilliseconds_;\n  std::array<bool, 256> keys_{};')
    probe.write_text(docking_headers(keys), encoding="utf-8")

    app_path = REPO / "src/app/Application.cpp"
    app = replace_once(app_path.read_text(encoding="utf-8"), "#include <dwmapi.h>", f'#include <dwmapi.h>\n#include "{probe.as_posix()}"')
    app = replace_once(app, "  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {",
                       "  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n  while (!window_->shouldClose()) {")
    app = replace_once(app, "    window_->pollEvents();\n    renderer_->processInput(dt);",
                       "    window_->pollEvents();\n    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n    renderer_->processInput(dt);")
    app = replace_once(app, "    renderer_->drawFrame(framebufferResized_);\n    if (renderer_->gfxCaptureComplete()) break;",
                       "    renderer_->drawFrame(framebufferResized_);\n    playback.afterFrame(window_->getNativeWindow(), *renderer_, dt);\n"
                       "    if (renderer_->gfxCaptureComplete()) break;")
    gui_path = REPO / "src/utility/GuiManager.cpp"
    gui = replace_once(gui_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>", "#include <imgui_stdlib.h>\n" + injected)
    gui = replace_once(gui, "  ImGui::NewFrame();", "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    anchor = "  const void *source = BimElementMetadataSource(inspection);"
    gui = replace_once(gui, anchor, BROWSER_OBSERVATION + anchor)
    anchor = "    ImGui::TextWrapped(\"Result %zu of %zu: %s\", bimElementSearchResult_ + 1,"
    gui = replace_once(gui, anchor, '    bim_editor_test::browser["keyboardResult"] = element.guid;\n' + anchor)
    anchor = "          inspection.selectObject(element.objectIndex);\n        ImGui::EndDisabled();"
    gui = replace_once(gui, anchor, "          inspection.selectObject(element.objectIndex);\n" + ROW_OBSERVATION + "        ImGui::EndDisabled();")
    anchor = "  const auto mode = measurementDraftMode();\n  if (mode == MeasurementMode::SurfaceSelection || mode == MeasurementMode::PlanarArea"
    gui = replace_once(gui, anchor, "  const auto mode = measurementDraftMode();\n" + MEASUREMENT_OBSERVATION +
                       "  if (mode == MeasurementMode::SurfaceSelection || mode == MeasurementMode::PlanarArea")
    anchor = "    ShowItemTooltip(label, ImGuiHoveredFlags_ForTooltip);\n    ImGui::PopID();\n  }\n  ImGui::EndDisabled();"
    gui = replace_once(gui, anchor, SAVED_OBSERVATION + anchor)
    for expression, label in (
        ('ImGui::BeginMenu("File")', '"File menu"'),
        ('ImGui::MenuItem("Save Project As…", nullptr, false, canSaveProject)', '"Save Project As"'),
        ('ImGui::InputText("##ReviewProjectFilePath", &reviewProjectFilePathInput_)', '"Project file"'),
        ('ImGui::Button(submitLabel)', 'submitLabel'),
        ('ImGui::BeginMenu("View")', '"View menu"'),
        ('ImGui::MenuItem("Measurements", "Ctrl+Shift+M", measurementsVisible_)', '"Measurements menu"'),
        ('ToolButton(option.label, option.tool, state.tool, option.tooltip)', 'option.label'),
        ('ImGui::BeginCombo("Snap", MeasurementSnapLabel(snap))', '"Measurement snap"'),
        ('ImGui::Selectable(label, snapMode == kind)', 'label'),
        ('ImGui::SmallButton("Undo annotation")', '"Undo annotation"'),
        ('ImGui::SmallButton(editableOutline ? "Edit saved outline" : "Edit saved measurement")', '"Edit saved measurement"'),
        ('ImGui::Selectable((label + "###SavedMeasurement").c_str(), selectedMeasurement_ == index)', '"Saved measurement"'),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget({label}, {expression})')
    measurements = gui.index('void GuiManager::drawMeasurementsWindow(')
    gui = gui[:measurements] + replace_once(gui[measurements:], 'ImGui::Button("Finish")',
        'keyboard_review_test::ObserveNativeWidget("Finish", ImGui::Button("Finish"))')
    numeric = gui.index('const bool valid = FiniteMeasurementPosition(measurementNumericEdit_);')
    gui = gui[:numeric] + gui[numeric:].replace('ImGui::SmallButton("Use coordinates")',
        'keyboard_review_test::ObserveNativeWidget("Use coordinates", ImGui::SmallButton("Use coordinates"))', 1)
    copies = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, path, docking_headers(code), target)
                                         for path, code, target in copies])


def observe(editor, description, predicate):
    def read():
        value = editor.keyboard("wait", frames=2)
        return value if predicate(value) else None
    return editor.wait(description, read, timeout=16)


def shell(state):
    return state["bimEditor"]


def browser(state):
    return shell(state)["browser"] or {}


def ruler(state):
    return shell(state)["measurement"] or {}


def selection(editor, guid):
    def picked(state):
        page = browser(state)
        return page.get("selection") == guid and page.get("rows", {}).get(guid, {}).get("selected") is True
    return observe(editor, f"BIM tree and viewport agree on {guid}", picked)


def measure_frames(editor, count):
    values = editor.keyboard("frame-series", count=count)["frameMilliseconds"]
    require(len(values) == count and all(math.isfinite(value) and value > 0 for value in values),
            "Native interactive loop did not report valid frame durations")
    ranks = np.quantile(values, [0.50, 0.95, 0.99]).tolist()
    return {"samples": count, "medianMs": ranks[0], "p95Ms": ranks[1], "p99Ms": ranks[2], "frameMilliseconds": values}


def extent(editor, size, dpi):
    state = observe(editor, f"visible native client size {size}", lambda row:
                    tuple(row["nativeClientSize"]) == tuple(size) and shell(row)["nativeVisible"] and
                    shell(row)["framebuffer"] == shell(row)["win32Client"])
    require(state["nativeDpi"] == dpi and math.isclose(state["styleScale"], dpi / 96, abs_tol=.01),
            f"Native Windows DPI/style scale did not match {dpi}: {state['nativeDpi']}, {state['styleScale']}")
    sizes = shell(state)
    for physical, logical, scale in zip(sizes["framebuffer"], sizes["imguiSize"], sizes["imguiFramebufferScale"], strict=True):
        require(abs(physical - logical * scale) <= 2, "ImGui logical extent and native framebuffer disagree")
    return state


def readback(editor, name, *, viewport=False):
    path = editor.work / (name + ".png")
    receipt = path.with_suffix(".png.capture.json")
    editor.keyboard("screenshot", path=str(path), viewportOnly=viewport)
    editor.wait(name, lambda: path.is_file() and receipt.is_file() and receipt.stat().st_size > 0, timeout=20)
    data = json.loads(receipt.read_bytes())
    require(data["source"] == ("viewport" if viewport else "window") and data["includesUi"] is (not viewport),
            "Capture did not use the requested native screenshot route")
    return path


def telemetry(editor, name):
    path = editor.work / (name + ".telemetry.json")
    editor.keyboard("telemetry", path=str(path))
    return json.loads(path.read_bytes())


def project_pixel(data, state, world):
    matrix = np.asarray(data["camera"]["unjitteredViewProjColumns"], dtype=float).T
    x, y, _, w = matrix @ [*world, 1.0]
    require(w > 0, f"Point is behind the native perspective viewport: {world}")
    width, height = state["nativeClientSize"]
    screen = [round((.5 + .5 * x / w) * width), round((.5 - .5 * y / w) * height)]
    lo, hi = shell(state)["dock"]["viewport"]
    require(all(lo[axis] + 8 <= screen[axis] <= hi[axis] - 8 for axis in (0, 1)),
            f"Projected BIM fixture point is under an editor panel: {screen}")
    return screen


def measure_value(editor, expected):
    return observe(editor, f"saved ruler at {expected} m", lambda row:
                   math.isclose((ruler(row).get("saved") or {}).get("value", math.nan), expected, abs_tol=1e-5))


def pointer_pick(editor, coordinate, guid):
    started = time.monotonic()
    editor.keyboard("click", position=coordinate)
    state = selection(editor, guid)
    return state, time.monotonic() - started


def assert_outline(before, after, center):
    with Image.open(before) as first, Image.open(after) as second:
        x, y = center
        region = (x - 76, y - 64, x + 76, y + 34)
        baseline = np.asarray(first.convert("RGB").crop(region), dtype=np.int16)
        selected = np.asarray(second.convert("RGB").crop(region), dtype=np.int16)
    changed = int((np.max(np.abs(baseline - selected), axis=2) > 24).sum())
    require(changed > 24, "Selecting the native BIM row produced no distinguishable viewport highlight")
    return changed


def geometry_snap(editor, expected, screen, *, left):
    direction = 1 if left else -1
    for dx, dy in ((4, -3), (6, -4), (2, -2), (8, -5), (10, -5)):
        position = [screen[0] + dx * direction, screen[1] + dy]
        hover = editor.keyboard("hover", position=position)
        candidate = ruler(hover).get("candidate")
        if (candidate and candidate.get("occurrence", "").endswith("Anchor B") and candidate.get("kind") == "Mesh vertex" and
                np.allclose(candidate["world"], expected, atol=1e-5, rtol=0)):
            editor.keyboard("click", position=position)
            return {"position": position, **candidate}
    raise AssertionError(f"Native vertex snap did not resolve {expected} near {screen}: {candidate}")


def edit_ruler(editor, original):
    editor.press("Edit saved measurement", "Measurements")
    focused = observe(editor, "native X coordinate field focused", lambda row:
                      row["wantTextInput"] and row["navWindow"] == "Measurements")
    suppressed = editor.keys("Ctrl", "O")
    require(suppressed["wantTextInput"] and suppressed["activeId"] == focused["activeId"],
            "Global Open Model shortcut pulled focus from the ruler numeric field")
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text="4.75")
    for _ in range(3):
        editor.keys("Tab")
    editor.press("Use coordinates", "Measurements")
    editor.press("Finish", "Measurements")
    changed = ruler(measure_value(editor, 1.25))["saved"]
    require(changed["id"] == original["id"] and not changed["anchors"][1]["geometry"],
            "Numeric correction did not update only the saved ruler endpoint")
    editor.press("Undo annotation", "Measurements")
    restored = ruler(measure_value(editor, 1.0))["saved"]
    require(restored == original, "Undo did not restore both original geometric snaps")
    return {"before": original, "edited": changed, "undone": restored, "shortcutKeptNumericFocus": True}


def save_project(editor, destination):
    click(editor, "File menu")
    click(editor, "Save Project As")
    click(editor, "Project file")
    observe(editor, "native project name field", lambda row: row["wantTextInput"])
    editor.keys("Ctrl", "A")
    editor.keyboard("text", text=str(destination))
    click(editor, "Save Project")

    def saved():
        try:
            return json.loads(destination.read_bytes())
        except (OSError, ValueError):
            return None
    return editor.wait("saved native BIM Review Project", saved, timeout=25)


def resize_docks(editor, dpi):
    current = extent(editor, SIZE, dpi)
    docks = shell(current)["dock"]
    left = docks["viewport"][1][0]
    right = docks["Scene Controls"]["position"][0]
    splitter = round((left + right) * .5)
    editor.keyboard("drag", position=[splitter, 535], end=[splitter + 55, 535])
    moved = observe(editor, "native dock splitter moved", lambda row:
                    shell(row)["dock"]["viewport"][1][0] > left + 24)
    resizes = []
    for size in ((1600, 1080), (1360, 1000), SIZE):
        started = time.monotonic()
        editor.keyboard("window-size", size=size)
        row = extent(editor, size, dpi)
        resizes.append({"client": row["nativeClientSize"], "framebuffer": shell(row)["framebuffer"],
                        "seconds": time.monotonic() - started})
    return {"initialViewportRight": left, "draggedViewportRight": shell(moved)["dock"]["viewport"][1][0], "resizes": resizes}


def author(editor, args, started, project):
    ready = extent(editor, SIZE, args.dpi)
    idle_memory = working_set(editor.process)
    cold = time.monotonic() - started
    idle = measure_frames(editor, 120)
    initial = telemetry(editor, "initial-bim")
    if args.expected_revision:
        require(initial["build"]["revision"] == args.expected_revision, "Unexpected native Release build")
    require(Path(initial["scene"]["auxiliary"]).resolve() == MODEL.resolve(), "The native app opened a different model")
    coords = {guid: project_pixel(initial, ready, center) for guid, center in CENTERS.items()}
    baseline = readback(editor, "before-bim-selection", viewport=True)

    editor.keys("Ctrl", "F")
    observe(editor, "keyboard focus entered the native BIM browser", lambda row: row["wantTextInput"] and
            row["navWindow"] == "Scene Controls")
    editor.keyboard("text", text="Anchor")
    observe(editor, "Anchor A is the first BIM result", lambda row: browser(row).get("keyboardResult") == ANCHOR_A)
    editor.keys("Down")
    observe(editor, "native Down moved to Anchor B", lambda row: browser(row).get("keyboardResult") == ANCHOR_B)
    editor.keys("Enter")
    selection(editor, ANCHOR_B)
    b_selected = readback(editor, "tree-selected-bim", viewport=True)
    changed_pixels = assert_outline(baseline, b_selected, coords[ANCHOR_B])

    _, pick_seconds = pointer_pick(editor, coords[ANCHOR_A], ANCHOR_A)
    picked_image = readback(editor, "viewport-selected-bim")
    click(editor, f"BIM row {ANCHOR_B}")
    selected = selection(editor, ANCHOR_B)
    dock = shell(selected)["dock"]["Scene Controls"]
    require(dock["id"] and dock["root"], "BIM browser is not docked in the main editor")

    click(editor, "Measure")
    click(editor, "Measurement snap")
    click(editor, "Mesh vertex")
    observe(editor, "selected mesh-vertex snap", lambda row: ruler(row).get("snap") == "Mesh vertex")
    positions = [project_pixel(initial, ready, vertex) for vertex in VERTICES]
    snaps = [geometry_snap(editor, vertex, pixel, left=(index == 0))
             for index, (vertex, pixel) in enumerate(zip(VERTICES, positions, strict=True))]
    observe(editor, "both BIM geometry points staged", lambda row: ruler(row).get("count") == 2)
    measurement_image = readback(editor, "snapped-bim-ruler")
    active_memory = working_set(editor.process)
    active = measure_frames(editor, 120)
    editor.keys("Ctrl", "Shift", "M")
    editor.press("Finish", "Measurements")
    original = ruler(measure_value(editor, 1.0))["saved"]
    require(len(original["anchors"]) == 2 and all(anchor["guid"] == ANCHOR_B and anchor["geometry"] and
            anchor["snap"] == "Mesh vertex" for anchor in original["anchors"]), "Saved ruler lost its authored IFC anchors")
    edits = edit_ruler(editor, original)

    editor.keys("Ctrl", "F")
    observe(editor, "native BIM browser restored after measuring", lambda row: row["wantTextInput"] and row["navWindow"] == "Scene Controls")
    editor.keys("Escape")
    click(editor, f"BIM row {ANCHOR_B}")
    selection(editor, ANCHOR_B)
    resize = resize_docks(editor, args.dpi)
    final = selection(editor, ANCHOR_B)
    data = save_project(editor, project)
    require(data["selection"]["ifcGuid"] == ANCHOR_B and len(data["measurements"]) == 1 and
            math.isclose(data["measurements"][0]["canonicalValue"], 1.0, abs_tol=1e-5),
            "The native Review Project lost the selected IFC element or restored ruler")
    return {"build": initial["build"], "gpu": initial["gpu"], "dpi": ready["nativeDpi"], "styleScale": ready["styleScale"],
            "coldStartSeconds": cold, "idle": idle, "measuring": active,
            "memory": {"idle": idle_memory, "measuring": active_memory},
            "selection": {"tree": ANCHOR_B, "viewport": ANCHOR_A, "pointerToObservedSeconds": pick_seconds,
                          "treeViewportChangedPixels": changed_pixels, "image": str(picked_image)},
            "measurement": {"snaps": snaps, "edit": edits, "image": str(measurement_image)},
            "window": {**resize, "savedDock": shell(final)["dock"]}}


def dock_ids(path):
    contents = path.read_text(encoding="utf-8")
    result = {}
    for panel in ("Scene Controls", "Measurements"):
        section = re.search(rf"^\[Window\]\[{re.escape(panel)}\]\n([^\[]+)", contents, re.M)
        require(section, f"The independent INI did not contain {panel}")
        dock = re.search(r"^DockId=(0x[0-9A-Fa-f]+)", section[1], re.M)
        require(dock, f"The independent INI did not save docking for {panel}")
        result[panel] = int(dock[1], 16)
    return result


def reopen(editor, args, result, ids):
    extent(editor, SIZE, args.dpi)
    initial = telemetry(editor, "reopened-bim")
    require(initial["reviewProject"]["selectedBimGuid"] == ANCHOR_B, "Reopened project did not select the same authored IFC occurrence")
    editor.keys("Ctrl", "F")
    observe(editor, "native saved BIM inspector opened", lambda row: row["wantTextInput"] and row["navWindow"] == "Scene Controls")
    editor.keys("Escape")
    scene = selection(editor, ANCHOR_B)
    active_dock = shell(scene)["dock"]["Scene Controls"]
    saved_dock = result["window"]["savedDock"]["Scene Controls"]
    require(active_dock["id"] == ids["Scene Controls"] and math.dist(active_dock["position"], saved_dock["position"]) <= 5,
            "Fresh native editor did not restore the dragged viewport layout")
    editor.keys("Ctrl", "Shift", "M")
    click(editor, "Saved measurement")
    measurement = measure_value(editor, 1.0)
    measure_dock = shell(measurement)["dock"]["Measurements"]
    require(measure_dock["id"] == ids["Measurements"] and ruler(measurement)["saved"] == result["measurement"]["edit"]["before"],
            "Reopened Review Project changed its measured geometry or measurements dock")
    image = readback(editor, "reopened-bim-and-ruler")
    return {"selection": ANCHOR_B, "dock": shell(measurement)["dock"], "image": str(image)}


def run(probe, work, args, env, layout, project, operation, *, restore=False):
    options = ["--validation", "--width", str(SIZE[0]), "--height", str(SIZE[1]), "--msaa", "1", "--no-taa",
               "--no-bloom", "--no-ddgi", "--no-ray-query", "--render-technique", "deferred-raster", "--sky", "plain",
               "--asset-cache-dir", str(work / "cache"), "--editor-layout", str(layout),
               "--review-recovery-dir", str(work / "recovery")]
    if restore:
        options += ["--review-project", str(project)]
    else:
        options += ["--model", str(MODEL), "--camera-position", *map(str, CAMERA), "--camera-target", *map(str, TARGET),
                    "--camera-fov", str(CAMERA_FOV)]
    started = time.monotonic()
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        outcome = operation(editor, started)
        editor.close()
        require(not (editor.work / "imgui.ini").exists(), "Native editor wrote its layout outside the explicit profile")
        return outcome
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private test executable.")
    parser.add_argument("--expected-revision", help="Require the exact native Release renderer revision.")
    parser.add_argument("--dpi", type=int, choices=(96, 144), default=144, help="Require this native monitor DPI.")
    args = parser.parse_args()
    require(os.name == "nt", "This native qualification requires Windows")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="bim-editor-windows-", dir=args.output_dir.resolve()))
    print(f"Windows BIM editor evidence {work}", flush=True)
    layout, project = work / "editor-layout.ini", work / "review.vsrproject"
    digest = hashlib.sha256(MODEL.read_bytes()).hexdigest()
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer", "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(args.build_dir.resolve(strict=True), work)
    (work / "initial").mkdir()
    result = run(probe, work / "initial", args, env, layout, project, lambda editor, started: author(editor, args, started, project))
    ids = dock_ids(layout)
    require(MODEL.name not in layout.read_text(encoding="utf-8"), "Editor layout retained the model source path")
    (work / "restored").mkdir()
    result["reopen"] = run(probe, work / "restored", args, env, layout, project,
                           lambda editor, _: reopen(editor, args, result, ids), restore=True)
    require(hashlib.sha256(MODEL.read_bytes()).hexdigest() == digest, "Native review changed the source IFC")
    result.update(model=str(MODEL), modelSha256=digest, layout=str(layout), project=str(project))
    write_json(work / "results.json", result)
    print("Windows native BIM editor qualification passed", flush=True)


if __name__ == "__main__":
    main()

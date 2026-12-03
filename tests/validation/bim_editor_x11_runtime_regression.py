"""Replay the BIM editor qualification fixture with native X11 pointer and keyboard input."""
import argparse
import ctypes as ct
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
from tempfile import mkdtemp
import time

import docked_editor_shell_x11_runtime_regression as shell
from bim_editor_qualification_fixture import (
    B_VERTICES, CAMERA_FOV, CAMERA_POSITION, CAMERA_TARGET, GUID_A, GUID_B, MODEL, WINDOW_SIZE,
)
from scene_linear_capture_x11 import Display, X11Desktop, Xid, bind, require


HEADER = Path(__file__).with_name("bim_editor_x11_probe.h")
SNAPSHOT = r"""
    if (subs_.bimManager) {
      if (const auto element = subs_.bimManager->metadataForObject(selectedBimObjectIndex_))
        info["bimSelection"] = {{"object", element->objectIndex}, {"guid", element->guid},
                                {"sourceId", element->sourceId}};
    }
    info["camera"] = nlohmann::json::array();
    const auto& projection = buffers_.cameraData.unjitteredViewProj;
    for (int c = 0; c < 4; ++c)
      info["camera"].push_back({projection[c][0], projection[c][1], projection[c][2], projection[c][3]});
    info["measurements"] = nlohmann::json::array();
    for (const auto& annotation : gui.measurementAnnotations())
      info["measurements"].push_back(bim_editor_probe::measurement(annotation));
    bim_editor_probe::addTo(info);
"""

MEASUREMENT_DRAFT = r"""
  bim_editor_probe::draftFrame = ImGui::GetFrameCount();
  auto points = nlohmann::json::array();
  for (const auto& anchor : measurementPoints_) points.push_back(bim_editor_probe::point(anchor.point));
  bim_editor_probe::draft = {{"points", std::move(points)},
      {"editing", measurementEditingIndex_.has_value()},
      {"numeric", {measurementNumericEdit_.x, measurementNumericEdit_.y, measurementNumericEdit_.z}},
      {"candidate", measurementCandidate_ ? bim_editor_probe::point(*measurementCandidate_) : nlohmann::json(nullptr)}};
"""


def replace_once(source, old, new):
    require(source.count(old) == 1, f"Native BIM test anchor is missing or ambiguous: {old!r}")
    return source.replace(old, new)


def observe(source, name, expression):
    return replace_once(source, expression, f'bim_editor_probe::control("{name}", {expression})')


def instrumented_sources():
    for path, code in shell.instrumented_sources():
        if path.name == "RendererFrontendVideoReview.cpp":
            code = f'#include "{HEADER.as_posix()}"\n#include "Container/renderer/bim/BimManager.h"\n' + code
            code = replace_once(code, "    return info;\n  }); };", SNAPSHOT + "    return info;\n  }); };")
        elif path.name == "GuiManager.cpp":
            code = f'#include "{HEADER.as_posix()}"\n' + code
            for name, expression in (
                ("File", 'ImGui::BeginMenu("File")'),
                ("Save Project As", 'ImGui::MenuItem("Save Project As…", nullptr, false, canSaveProject)'),
                ("Project path", 'ImGui::InputText("##ReviewProjectFilePath", &reviewProjectFilePathInput_)'),
                ("Save Project", "ImGui::Button(submitLabel)"),
                ("Undo annotation", 'ImGui::SmallButton("Undo annotation")'),
                ("Edit saved measurement", 'ImGui::SmallButton(editableOutline ? "Edit saved outline" : "Edit saved measurement")'),
            ):
                code = observe(code, name, expression)
            code = replace_once(code, """
        if (selectableAssetName(
                "##BimElementIdentity", identity,
                inspection.hasSelection &&
                    inspection.selectedObjectIndex == element.objectIndex,
                ImGuiSelectableFlags_None, ImGui::GetFrameHeight()))
""", """
        const bool selected = inspection.hasSelection && inspection.selectedObjectIndex == element.objectIndex;
        if (bim_editor_probe::bimRow(element.guid, element.objectIndex, selected, selectableAssetName(
                "##BimElementIdentity", identity, selected, ImGuiSelectableFlags_None, ImGui::GetFrameHeight())))
""")
            anchor = code.index('  ScrollBimInputIntoViewOnFocusRequest();', code.index('"##BimElementSearch"'))
            code = code[:anchor] + '  bim_editor_probe::control("BIM search", confirmResult);\n' + code[anchor:]
            anchor = code.index("const bool valid = FiniteMeasurementPosition(measurementNumericEdit_);")
            code = code[:anchor] + code[anchor:].replace('ImGui::SmallButton("Use coordinates")',
                'bim_editor_probe::control("Use coordinates", ImGui::SmallButton("Use coordinates"))', 1)
            first = code.index("void GuiManager::drawMeasurementSnapControls")
            last = code.index("void GuiManager::drawMeasurementsWindow", first)
            snap = observe(code[first:last], "Snap", 'ImGui::BeginCombo("Snap", MeasurementSnapLabel(snap))')
            snap = replace_once(snap, "if (ImGui::Selectable(label, snapMode == kind))",
                "if (bim_editor_probe::control(label, ImGui::Selectable(label, snapMode == kind)))")
            code = code[:first] + snap + code[last:]
            first = code.index("void GuiManager::drawMeasurementsWindow")
            last = code.index("void GuiManager::drawMeasurementAnnotations(", first)
            measurement = code[first:last]
            measurement = observe(measurement, "Pick in viewport", 'ImGui::Button("Pick in viewport")')
            measurement = observe(measurement, "Finish", 'ImGui::Button("Finish")')
            measurement = shell.insert_after(measurement,
                "  const bool keyboardEntry = std::exchange(measurementsKeyboardEntryRequested_, false);", MEASUREMENT_DRAFT)
            code = code[:first] + measurement + code[last:]
        yield path, code


def set_xft_dpi(desktop, scale):
    # Keep the private X server connected without resetting its resource
    # database when the short-lived resource-setting operation completes.
    xlib = desktop._x
    root = desktop.root
    property_atom = desktop._atom(b"RESOURCE_MANAGER")
    string_atom = 31  # XA_STRING
    dpi = round(96 * scale)
    resource = f"Xft.dpi:\t{dpi}\n".encode("ascii")
    bind(xlib, "XChangeProperty", ct.c_int, Display, Xid, Xid, Xid, ct.c_int,
         ct.c_int, ct.c_char_p, ct.c_int)
    xlib.XChangeProperty(desktop.display, root, property_atom, string_atom, 8, 0, resource, len(resource))
    desktop._sync()
    actual_type, count, left = Xid(), Xid(), Xid()
    form, result = ct.c_int(), ct.c_void_p()
    status = xlib.XGetWindowProperty(desktop.display, root, property_atom, 0, 16, False, string_atom,
                                   ct.byref(actual_type), ct.byref(form), ct.byref(count),
                                   ct.byref(left), ct.byref(result))
    try:
        require(status == 0 and result and form.value == 8 and actual_type.value == string_atom
                and left.value == 0 and ct.string_at(result, count.value) == resource,
                f"X11 root resource manager did not retain the requested Xft.dpi {dpi}")
    finally:
        if result:
            xlib.XFree(result)
    return dpi


def selected(state, guid):
    return state.get("bimSelection", {}).get("guid") == guid


def widget(state, name):
    return state["bimUi"]["controls"].get(name, {})


def nav_focus(state, name):
    item = widget(state, name).get("id")
    return bool(item and state["bimUi"]["navigationId"] == item)


def close_value(value, expected):
    return math.isclose(value, expected, rel_tol=0.0, abs_tol=0.0001)


def close_point(point, expected):
    return len(point) == 3 and all(close_value(a, b) for a, b in zip(point, expected, strict=True))


def project(state, world):
    columns = state["camera"]
    point = (*world, 1)
    clip = [sum(column[axis] * weight for column, weight in zip(columns, point, strict=True))
            for axis in range(4)]
    require(clip[3] > 0, f"Fixture point {world} lies behind the actual camera")
    width, height = state["nativeClient"]
    screen = [(clip[0] / clip[3] + 1) * width / 2, (1 - clip[1] / clip[3]) * height / 2]
    center = state["central"]
    require(all(origin < p < origin + span for origin, span, p in
                zip(center["position"], center["size"], screen, strict=True)),
            f"Fixture point {world} projects outside the native viewport at {screen}")
    return screen


class BimEditor(shell.Editor):
    def control(self, name, *, scroll=None):
        def find():
            state = self.state()
            point = widget(state, name).get("point")
            if point:
                return point
            if scroll:
                panel = state["bimUi"]["measurementPanel"]
                require(panel and panel["visible"], f"The measurement panel is hidden while locating {name}")
                x, y = [round(origin + span * .65) for origin, span in zip(
                    panel["position"], panel["size"], strict=True)]
                self.xdo("mousemove", "--window", self.window, x, y, "click", 5 if scroll == "down" else 4)
            return None

        target = self.wait(f"visible native BIM control {name}", find)
        self.hover(target)
        self.click_widget(self.wait(f"stable native BIM control {name}", find))

    def outcome(self, label, predicate):
        state = self.observe(label, predicate)
        print(label, flush=True)
        return state


def inspect_selection(editor, initial):
    editor.key("ctrl+f")
    editor.observe("Ctrl+F focused the BIM element search", lambda row:
                   row["wantTextInput"] and widget(row, "BIM search").get("id") == row["bimUi"]["activeId"])
    editor.text("Anchor")
    editor.observe("the three authored BIM element rows are found", lambda row:
                   GUID_A in row["bimUi"]["rows"] and GUID_B in row["bimUi"]["rows"])
    editor.key("Down")
    editor.key("Return")
    keyboard = editor.outcome("Keyboard search and Down/Enter selected Anchor B", lambda row: selected(row, GUID_B))
    editor.control(GUID_A)
    tree = editor.outcome("Native BIM row click selected Anchor A", lambda row:
                          selected(row, GUID_A) and row["bimUi"]["rows"].get(GUID_A, {}).get("selected"))
    require(tree["bimSelection"]["object"] == tree["bimUi"]["rows"][GUID_A]["object"], "Anchor A identity mismatch")
    target = project(initial, (4, 1, -2))
    editor.hover(target)
    editor.observe("BIM scene point is owned by the viewport", lambda row: not row["wantCaptureMouse"])
    started = time.monotonic()
    editor.click(target)
    viewport = editor.outcome("Native viewport pick selected the corresponding Anchor B row", lambda row:
                              selected(row, GUID_B) and row["bimUi"]["rows"].get(GUID_B, {}).get("selected"))
    require(viewport["bimSelection"]["object"] == viewport["bimUi"]["rows"][GUID_B]["object"],
            "The viewport pick and BIM row disagree on Anchor B")
    return {"keyboard": keyboard["bimSelection"], "row": tree["bimSelection"],
            "viewport": viewport["bimSelection"], "viewportPoint": target,
            "inputToObservedPickMs": 1000 * (time.monotonic() - started)}


def measure_in_viewport(editor, initial):
    editor.key("ctrl+shift+m")
    panel_state = editor.observe("Measurements is docked in the main window", lambda row:
        row["bimUi"]["measurementPanel"] and row["bimUi"]["measurementPanel"]["visible"]
        and row["bimUi"]["measurementPanel"]["dockId"]
        and row["bimUi"]["measurementViewport"] == row["bimUi"]["mainViewport"])
    editor.control("Pick in viewport")
    editor.observe("The measurement viewport picker is active", lambda row:
                   row["bimUi"]["draft"] and widget(row, "Snap") and not widget(row, "Pick in viewport"))
    editor.control("Snap")
    editor.control("Mesh vertex")
    interior = project(initial, (4, 1, -2))
    screen_points = []
    for index, world in enumerate(B_VERTICES):
        corner = project(initial, world)
        dx, dy = [q - p for p, q in zip(corner, interior, strict=True)]
        length = math.hypot(dx, dy)
        screen = [corner[0] + 4 * dx / length, corner[1] + 4 * dy / length]
        editor.hover(screen)
        editor.observe(f"Visible geometry supplies mesh vertex {index + 1}", lambda row:
                       row["bimUi"]["draft"] and (candidate := row["bimUi"]["draft"]["candidate"])
                       and candidate["vertex"] and close_point(candidate["world"], world))
        editor.click(screen)
        editor.outcome(f"Native viewport click committed mesh vertex {index + 1}", lambda row:
                       row["bimUi"]["draft"] and len(row["bimUi"]["draft"]["points"]) == index + 1
                       and row["bimUi"]["draft"]["points"][index]["vertex"]
                       and close_point(row["bimUi"]["draft"]["points"][index]["world"], world))
        screen_points.append(screen)
    editor.control("Finish")
    measured = editor.outcome("Saved the one-metre metric ruler", lambda row:
                              len(row["measurements"]) == 1 and close_value(row["measurements"][0]["value"], 1))
    original = measured["measurements"][0]
    require(original["metres"] and len(original["anchors"]) == 2, original)
    for anchor, vertex in zip(original["anchors"], B_VERTICES, strict=True):
        require(anchor["geometry"] and anchor["vertex"] and anchor["guid"] == GUID_B
                and close_point(anchor["world"], vertex), f"Invalid saved geometry anchor: {anchor}")
    return panel_state["bimUi"]["measurementPanel"], original, screen_points


def edit_measurement(editor, original):
    editor.control("Edit saved measurement", scroll="down")
    editor.key("ctrl+shift+m")
    edit = editor.observe("Keyboard focused the second saved anchor's numeric coordinates", lambda row:
        row["wantTextInput"] and row["bimUi"]["activeId"] and row["bimUi"]["draft"]
        and row["bimUi"]["draft"]["editing"] and close_point(row["bimUi"]["draft"]["numeric"], B_VERTICES[1]))
    editor.text("4.75")
    for _ in range(3):
        editor.key("Tab")
    editor.observe("Tab traversed X/Y/Z to Use coordinates", lambda row: nav_focus(row, "Use coordinates"))
    editor.key("Return")
    editor.observe("The native numeric edit moved only the second endpoint", lambda row:
                   row["bimUi"]["draft"] and len(row["bimUi"]["draft"]["points"]) == 2
                   and close_point(row["bimUi"]["draft"]["points"][1]["world"], (4.75, .875, -2)))
    editor.control("Finish", scroll="up")
    corrected = editor.outcome("Numeric edit saved a 1.25 metre ruler", lambda row:
                               len(row["measurements"]) == 1 and close_value(row["measurements"][0]["value"], 1.25))
    require(corrected["measurements"][0]["id"] == original["id"], "Edit replaced the saved measurement identity")
    editor.control("Undo annotation", scroll="down")
    undone = editor.outcome("Undo restored the exact saved geometric ruler", lambda row: row["measurements"] == [original])
    return {"numericFocus": edit["bimUi"]["activeId"], "original": original,
            "edited": corrected["measurements"][0], "undone": undone["measurements"][0]}


def memory(editor):
    status = Path(f"/proc/{editor.process.pid}/status").read_text(encoding="ascii")
    return {name: 1024 * int(line.split()[1])
            for name in ("VmRSS", "VmHWM") for line in status.splitlines() if line.startswith(f"{name}:")}


def save_project(editor, destination):
    editor.control("File")
    editor.control("Save Project As")
    editor.control("Project path")
    editor.text(destination)
    editor.control("Save Project")
    editor.wait("saved portable review project", destination.is_file)
    content = json.loads(destination.read_bytes())
    require(content["selection"]["ifcGuid"] == GUID_B, "The review file lost the authoritative BIM selection GUID")
    records = content["measurements"]
    require(len(records) == 1 and close_value(records[0]["canonicalValue"], 1), "The saved ruler lost its value")
    return {"file": destination.name, "sha256": hashlib.sha256(destination.read_bytes()).hexdigest(),
            "selection": content["selection"], "measurementId": records[0]["id"]}


def exercise(editor, work, scale, expected_revision, initial):
    require(initial["nativeClient"] == list(WINDOW_SIZE) and initial["resolution"] == list(WINDOW_SIZE), initial)
    if expected_revision:
        require(initial["build"]["revision"] == expected_revision, "The private probe has an unexpected native revision")
    require(close_value(initial["styleDpiScale"], scale),
            f"GLFW/ImGui reported DPI {initial['styleDpiScale']}, expected {scale}")
    baseline = {"frames": shell.resource_timing(initial), "memoryBytes": memory(editor)}
    selection = inspect_selection(editor, initial)
    panel, original, snap_points = measure_in_viewport(editor, initial)
    measurement = edit_measurement(editor, original)
    active = editor.state()
    report = {"build": initial["build"], "gpu": initial["gpu"], "validation": initial["validationEnabled"],
              "framebufferScale": initial["framebufferScale"], "styleDpiScale": initial["styleDpiScale"],
              "centralViewport": initial["central"],
              "idle": baseline, "active": {"frames": shell.resource_timing(active), "memoryBytes": memory(editor)},
              "selection": selection, "measurement": measurement, "snapPoints": snap_points,
              "initialMeasurementDock": panel}
    editor.menu("Video review")
    editor.menu("Dock Video below Scene Controls")
    editor.menu("Scene hierarchy")
    docked = editor.outcome("The native desktop dock action split the right sidebar", lambda row:
                           shell.editor_pair(row) and selected(row, GUID_B))
    report["docked"] = {name: docked[name] for name in ("sceneControls", "videoReview")}
    report["resizes"] = []
    for dimensions in ((1600, 1080), (1360, 1000), WINDOW_SIZE):
        started = time.monotonic()
        editor.resize(*dimensions)
        resized = editor.observe("BIM selection and docking survived native X11 resize", lambda row:
                                 row["resolution"] == list(dimensions) and selected(row, GUID_B)
                                 and shell.editor_pair(row))
        report["resizes"].append({"seconds": time.monotonic() - started, **shell.resource_timing(resized)})
    report["project"] = save_project(editor, work / "bim-review.vsrproject")
    report["operatorPng"] = shell.screenshot(editor, work, "bim-operator", True).name
    return report


def run_scale(exe, desktop, output, scale, expected_revision, timeout):
    work = Path(mkdtemp(prefix=f"bim-x11-{round(scale * 100)}-", dir=output))
    print(f"Native BIM X11 evidence {work}", flush=True)
    dpi = set_xft_dpi(desktop, scale)
    fixture_path = work / MODEL.name
    shutil.copyfile(MODEL, fixture_path)
    original_hash = hashlib.sha256(MODEL.read_bytes()).hexdigest()
    fixture = {"windowSize": WINDOW_SIZE}
    environment = {key: value for key, value in os.environ.items()
                   if not key.startswith(("CONTAINER_RENDERER_MCP", "CONTAINER_ASSISTANT", "CONTAINER_VIDEO_"))}
    layout = work / "bim-layout.ini"
    scene_arguments = ["--model", str(fixture_path), "--camera-position", *map(str, CAMERA_POSITION),
                       "--camera-target", *map(str, CAMERA_TARGET), "--camera-fov", str(CAMERA_FOV)]
    started = time.monotonic()
    initial = BimEditor(desktop, exe, work / "first", layout, fixture_path, fixture, environment, timeout,
                        scene_arguments=scene_arguments)
    try:
        initial.ready()
        first_frame = initial.outcome("Native BIM editor rendered its fixed 1440 x 1080 camera", lambda row:
                                      row["submittedFrames"] >= 4 and row.get("central")
                                      and row["sceneControls"] and row["sceneControls"]["visible"])
        cold = time.monotonic() - started
        report = exercise(initial, work, scale, expected_revision, first_frame)
        initial.close()
    finally:
        initial.stop()
    require(layout.is_file() and "[Docking][Data]" in layout.read_text(encoding="utf-8"),
            "The application did not save docking in the isolated editor INI")
    project_path = work / report["project"]["file"]
    reopened = BimEditor(desktop, exe, work / "restored", layout, fixture_path, fixture, environment, timeout,
                         scene_arguments=["--review-project", str(project_path)])
    try:
        reopened.ready()
        restored = reopened.outcome("Independent relaunch restored the BIM GUID and exact ruler", lambda row:
                                   selected(row, GUID_B) and row["measurements"] == [report["measurement"]["undone"]])
        require(close_value(restored["styleDpiScale"], scale), "The restored editor changed scale")
        restored_dock = shell.verify_layout(reopened, report["docked"])
        reopened.close()
    finally:
        reopened.stop()
    require(hashlib.sha256(MODEL.read_bytes()).hexdigest() == original_hash
            and hashlib.sha256(fixture_path.read_bytes()).hexdigest() == original_hash, "A fixture payload was modified")
    report.update({"schema": "container.bim-editor-x11-regression", "version": 1, "wsi": "X11",
                   "machine": platform.platform(), "physicalViewport": WINDOW_SIZE, "xftDpi": dpi,
                   "coldStartSeconds": cold, "fixtureSha256": original_hash, "layout": layout.name,
                   "restoredSelection": restored["bimSelection"], "restoredDock": restored_dock})
    shell.atomic_text(work / "results.json", json.dumps(report, indent=2) + "\n")
    print(f"PASS native BIM X11 editor at {round(scale * 100)}% scale", flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", required=True, type=Path)
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--dpi", type=float, choices=(1.0, 1.5), action="append")
    parser.add_argument("--expected-revision")
    parser.add_argument("--timeout", type=float, default=75)
    args = parser.parse_args()
    require(sys.platform.startswith("linux") and os.environ.get("DISPLAY") and shutil.which("xdotool"),
            "Run in a private Linux X11/Xvfb display with xdotool")
    output = args.output_dir.resolve()
    output.mkdir(parents=True, exist_ok=True)
    exe = args.probe_exe.resolve(strict=True) if args.probe_exe else shell.build_probe(
        args.build_dir.resolve(strict=True), Path(mkdtemp(prefix="bim-x11-probe-", dir=output)), instrumented_sources)
    desktop = X11Desktop(*WINDOW_SIZE)
    try:
        for scale in args.dpi or (1.0, 1.5):
            run_scale(exe, desktop, output, scale, args.expected_revision, args.timeout)
    finally:
        desktop.close()


if __name__ == "__main__":
    main()

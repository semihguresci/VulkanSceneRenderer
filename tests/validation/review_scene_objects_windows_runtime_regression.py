#!/usr/bin/env python3
"""Verify native authorship, viewport rendering, and project object round trips."""

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct
from tempfile import mkdtemp

from PIL import Image, ImageDraw

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja


PANEL = "Authored objects"
CAMERA = (0, 0, 9)
POINT_NAME = "Survey marker"
POINT_START = (-2.2, 1.35, 0.0)
POINT_MOVED = (-2.4, 1.55, 0.0)
POINT_OFFSET = (0.18, -0.07, 0.0)
LINE_NAME = "Survey path"
LINE_ORIGIN = (-2.1, -1.05, 0.0)
LINE_VERTICES = ((0.0, 0.0, 0.0), (0.65, 0.45, 0.0), (1.3, 0.05, 0.0))
SIGN_NAME = "Station sign"
SIGN_TEXT = "STATION A"
SIGN_ORIGIN = (0.19, 1.45, 0.0)
SIGN_DIMENSIONS = (1.55, 0.55)
IMAGE_NAME = "Reference card"
IMAGE_ORIGIN = (0.12, -1.0, 0.0)
IMAGE_DIMENSIONS = (1.4, 0.875)
IMAGE_PIXELS = (64, 40)
IMAGE_COLORS = ((239, 42, 46), (32, 235, 84), (18, 123, 241), (255, 202, 22))
NOTE_NAME = "Inspection note"
NOTE_TEXT = "First pass complete\nCheck west joint"
NOTE_ORIGIN = (-2.35, 0.45, 0.0)
MESH_NAME = "Mesh marker"
MESH_ORIGIN = (-1.05, -0.30, -0.20)
MESH_COPY_NAME = "Mesh marker second placement"
MESH_COPY_ORIGIN = (0.24, 0.40, -0.20)
BIM_NAME = "BIM marker"
BIM_ORIGIN = (-2.05, 0.1, 1.5)
BIM_COPY_NAME = "BIM marker second placement"
BIM_COPY_ORIGIN = (-0.7, -1.25, 1.65)
MEASUREMENT_NAME = "Existing calibration ruler"
MEASUREMENT_ID = 7001
MEASUREMENT_ANCHORS = ((-0.8, -1.92, 0.0), (0.45, -1.92, 0.0))
MEASUREMENT_VALUE = 1.25
VIEWPOINT_XML = """<VisualizationInfo Guid="2eef5bf7-652e-48c9-8f78-ee8cefbeb73e">
  <PerspectiveCamera>
    <CameraViewPoint><X>0</X><Y>-9</Y><Z>0</Z></CameraViewPoint>
    <CameraDirection><X>0</X><Y>1</Y><Z>0</Z></CameraDirection>
    <CameraUpVector><X>0</X><Y>0</Y><Z>1</Z></CameraUpVector>
    <FieldOfView>43</FieldOfView><AspectRatio>1.36</AspectRatio>
  </PerspectiveCamera>
</VisualizationInfo>
"""


def require(condition, detail):
    if not condition:
        raise AssertionError(detail)


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def fingerprint(path):
    contents = path.read_bytes()
    return {"sha256": sha256(contents).hexdigest(), "byteSize": len(contents)}


def fixture_gltf(path, name, half_extent, color, translation):
    # A self-contained, two-triangle unlit badge gives a well-defined viewport
    # sample while making a rewritten or separately imported asset detectable.
    h = half_extent
    positions = [(-h, -h, 0), (h, -h, 0), (h, h, 0), (-h, h, 0)]
    data = b"".join(struct.pack("<3f", *position) for position in positions)
    data += struct.pack("<6H", 0, 1, 2, 0, 2, 3)
    encoded = base64.b64encode(data).decode("ascii")
    write_json(path, {
        "asset": {"version": "2.0", "generator": "Authored object viewport fixture"},
        "extensionsUsed": ["KHR_materials_unlit"],
        "scene": 0, "scenes": [{"nodes": [0]}],
        "nodes": [{"name": name, "mesh": 0, "translation": translation}],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1, "material": 0}]}],
        "materials": [{
            "doubleSided": True, "extensions": {"KHR_materials_unlit": {}},
            "pbrMetallicRoughness": {"baseColorFactor": [*color, 1.0], "metallicFactor": 0, "roughnessFactor": 1},
        }],
        "buffers": [{"uri": "data:application/octet-stream;base64," + encoded, "byteLength": len(data)}],
        "bufferViews": [
            {"buffer": 0, "byteOffset": 0, "byteLength": 48, "target": 34962},
            {"buffer": 0, "byteOffset": 48, "byteLength": 12, "target": 34963},
        ],
        "accessors": [
            {"bufferView": 0, "componentType": 5126, "count": 4, "type": "VEC3",
             "min": [-h, -h, 0], "max": [h, h, 0]},
            {"bufferView": 1, "componentType": 5123, "count": 6, "type": "SCALAR"},
        ],
    })


def fixture_image(path):
    width, height = IMAGE_PIXELS
    image = Image.new("RGB", IMAGE_PIXELS)
    draw = ImageDraw.Draw(image)
    for index, rgb in enumerate(IMAGE_COLORS):
        x, y = (index % 2) * (width // 2), (index // 2) * (height // 2)
        draw.rectangle((x, y, x + width // 2 - 1, y + height // 2 - 1), fill=rgb)
    image.save(path)


def typed_measurement():
    return {
        "id": MEASUREMENT_ID, "name": MEASUREMENT_NAME, "kind": "twoPoint", "visible": True,
        "displayUnit": "cm", "canonicalUnit": "m", "canonicalValue": MEASUREMENT_VALUE,
        "horizontalDistance": MEASUREMENT_VALUE, "elevationDelta": 0.0,
        "calibrationStatus": "known", "metersPerRendererUnit": 1.0,
        "status": "verified", "loopVertexCounts": [], "plane": "asDrawn", "regionBox": None,
        "anchors": [{
            "worldPosition": position, "fromGeometry": False, "snapKind": "hitPoint",
            "occurrenceLabel": "Entered coordinates", "metersPerRendererUnit": 1.0, "status": "verified",
            "worldEdge": None, "worldFace": None, "source": None,
        } for position in MEASUREMENT_ANCHORS],
    }


def fixtures(work):
    bundle = work / "project"
    assets = bundle / "assets"
    assets.mkdir(parents=True)
    base = assets / "base.gltf"
    mesh = assets / "project-marker.gltf"
    bim = assets / "millimetre-anchors.ifc"
    image = assets / "reference-chart.png"
    fixture_gltf(base, "Primary review background", 0.85, (0.08, 0.10, 0.14), (0, 0.12, -0.9))
    fixture_gltf(mesh, "Reusable unlit badge", 0.30, (0.018, 0.48, 0.86), (0, 0, 0))
    shutil.copyfile(REPO / "tests/fixtures/measurement/ruler-millimetres.ifc", bim)
    fixture_image(image)
    paths = {"base": base, "mesh": mesh, "bim": bim, "image": image}
    fingerprints = {key: fingerprint(path) for key, path in paths.items()}
    start = bundle / "legacy-review.vsrproject"
    write_json(start, {
        "format": "VulkanSceneRendererReviewProject",
        "version": 3,
        "viewpointXml": VIEWPOINT_XML, "viewpointStateXml": VIEWPOINT_XML,
        "selection": None, "annotationPaths": [],
        "sources": [{
            "key": "primary", "kind": "primaryGltf", "path": base.relative_to(bundle).as_posix(),
            "fingerprint": fingerprints["base"], "importScale": 1.0, "metresPerSourceUnit": 1.0,
            "placementTranslation": [0, 0, 0], "gltfScene": 0, "placementMatrix": None, "dependencies": [],
        }],
        "measurements": [typed_measurement()],
    })
    return paths, fingerprints, start


def verify_measurements(document):
    annotation, = document["measurements"]
    expected = json.loads(json.dumps(typed_measurement()))
    require(annotation == expected, f"The typed prior ruler changed: {annotation}")


def verify_fixtures(paths, fingerprints, start):
    root = json.loads(start.read_bytes())
    verify_measurements(root)
    require(root["version"] == 3 and root["sources"][0]["fingerprint"] == fingerprints["base"], "Invalid legacy fixture")
    require(all(fingerprint(path) == fingerprints[key] for key, path in paths.items()), "Fixture changed while preparing it")
    with Image.open(paths["image"]) as image:
        require(image.size == IMAGE_PIXELS, "Invalid source image size")
        for index, rgb in enumerate(IMAGE_COLORS):
            x = IMAGE_PIXELS[0] * (1 if index % 2 == 0 else 3) // 4
            y = IMAGE_PIXELS[1] * (1 if index // 2 == 0 else 3) // 4
            require(image.getpixel((x, y)) == rgb, "Reference image color patch is wrong")


OBSERVATION = r"""
#pragma once
#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>

namespace authored_object_test {
inline bool observe(std::string_view label, bool result) {
  if (!label.starts_with("##")) label = label.substr(0, label.find("##"));
  return keyboard_review_test::ObserveNativeWidget(label, result);
}

inline bool observeDimensions(bool result) {
  observe("##AuthoredDimensions", result);
  const auto group = keyboard_review_test::nativeWidgets.find("##AuthoredDimensions");
  if (group == keyboard_review_test::nativeWidgets.end()) return result;
  const auto area = group->second;
  const auto middle = area.GetCenter().x;
  keyboard_review_test::nativeWidgets.insert_or_assign("Authored width", ImRect(area.Min, {middle, area.Max.y}));
  keyboard_review_test::nativeWidgets.insert_or_assign("Authored height", ImRect({middle, area.Min.y}, area.Max));
  return result;
}

inline int overlayFrame{};
inline nlohmann::json overlay = nlohmann::json::object();

inline nlohmann::json pixel(ImVec2 point) {
  const auto screen = ImGui::GetMainViewport()->Pos;
  return {point.x - screen.x, point.y - screen.y};
}

inline nlohmann::json color(ImU32 value) {
  return {(value >> IM_COL32_R_SHIFT) & 255, (value >> IM_COL32_G_SHIFT) & 255,
          (value >> IM_COL32_B_SHIFT) & 255};
}

inline void beginOverlay(ImVec2 min, ImVec2 max) {
  overlayFrame = ImGui::GetFrameCount();
  overlay = {{"viewport", {pixel(min), pixel(max)}}, {"nodes", nlohmann::json::object()}};
}

inline nlohmann::json& marker(std::uint64_t id) { return overlay["nodes"][std::to_string(id)]; }

inline void point(std::uint64_t id, ImVec2 anchor, ImU32 tint) {
  marker(id)["point"] = pixel(anchor);
  marker(id)["tint"] = color(tint);
}

inline void segment(std::uint64_t id, const std::array<ImVec2, 2>& endpoints, ImU32 tint) {
  marker(id)["lines"].push_back({pixel(endpoints[0]), pixel(endpoints[1])});
  marker(id)["tint"] = color(tint);
}

inline void quad(std::uint64_t id, const std::array<ImVec2, 4>& points, std::string_view text) {
  auto coordinates = nlohmann::json::array();
  for (const auto& value : points) coordinates.push_back(pixel(value));
  marker(id)["quad"] = std::move(coordinates);
  marker(id)["text"] = text;
}

inline void note(std::uint64_t id, ImVec2 min, ImVec2 max, std::string_view text) {
  marker(id)["textBounds"] = {pixel(min), pixel(max)};
  marker(id)["text"] = text;
}
}
"""

PANEL_OBSERVATION = r"""
      if (const auto* panel = ImGui::FindWindowByName("Authored objects")) {
        const auto origin = ImGui::GetMainViewport()->Pos;
        result["authoredPanel"] = {{"docked", panel->DockId != 0},
            {"visible", panel->LastFrameActive == context->FrameCount && !panel->Hidden && !panel->Collapsed},
            {"position", {panel->Pos.x - origin.x, panel->Pos.y - origin.y}},
            {"size", {panel->Size.x, panel->Size.y}}, {"scrollY", panel->Scroll.y},
            {"scrollMaxY", panel->ScrollMax.y}};
      }
      if (authored_object_test::overlayFrame == context->FrameCount)
        result["authoredOverlay"] = authored_object_test::overlay;
"""


def overlay_probe_source(references):
    source = REPO / "src/renderer/core/RendererFrontendReviewSceneObjects.cpp"
    code = references + "\n" + source.read_text(encoding="utf-8")
    additions = [
        ("  draw.PushClipRect(min, max, true);",
         "  authored_object_test::beginOverlay(min, max);"),
        ("          draw.AddLine((*segment)[0], (*segment)[1], tint, 2.25f * dpi);",
         "          authored_object_test::segment(node.id, *segment, tint);"),
        ("      draw.AddCircleFilled(*anchor, 3.5f * dpi, tint);",
         "      authored_object_test::point(node.id, *anchor, tint);"),
        ("                     IM_COL32_WHITE, node.text.c_str(), nullptr, wrap);",
         "        authored_object_test::note(node.id, first, last, node.text);"),
        ("      drawWorldSign(draw, node, *quad, tint);",
         "      authored_object_test::quad(node.id, *quad, node.text);"),
        ('        state.displayed[node.id] = "image";',
         '        authored_object_test::quad(node.id, *quad, "");'),
    ]
    for anchor, observe in additions:
        code = replace_once(code, anchor, anchor + "\n" + observe)
    model_branch = r"""
    if (node.kind == Kind::Model) {
      const auto& model = state.world.at(node.id);
      if (model.visible) {
        const auto* asset = findAsset(state.document, node);
        // The copied millimetre fixture's first triangle contains this local
        // point after import. A mesh badge is centred at its source origin.
        const auto sample = asset && asset->kind == AssetKind::Bim ? glm::dvec4{1, 1, -2, 1}
                                                                  : glm::dvec4{0, 0, 0, 1};
        if (const auto projected = projector.point(glm::dvec3(model.world * sample)))
          authored_object_test::marker(node.id)["modelSample"] = authored_object_test::pixel(*projected);
      }
      continue;
    }"""
    code = replace_once(code, "    if (node.kind == Kind::Model) continue;", model_branch)
    return source, code, "src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontendReviewSceneObjects.cpp.obj"


def build_probe(build, work, *, keyboard_probe=None, gui_probe=None, overlay_probe=None, extra_sources=()):
    ninja = release_ninja(build)
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8")
    imgui_config = re.search(r"^imgui_DIR:[^=]+=(.+)$", cache, re.M)
    require(imgui_config, "The release CMake cache does not identify the linked ImGui package")
    imgui_include = Path(imgui_config[1]).resolve(strict=True).parents[1] / "include"

    def docking_headers(code):
        for header in ("imgui.h", "imgui_internal.h", "imgui_stdlib.h", "imgui_impl_glfw.h", "imgui_impl_vulkan.h"):
            code = code.replace(f"#include <{header}>", f'#include "{(imgui_include / header).as_posix()}"')
        return code

    common = work / "authored_object_common_observation.h"
    common.write_text(docking_headers(OBSERVATION_HEADER.read_text(encoding="utf-8")), encoding="utf-8")
    observation = work / "authored_object_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    references = f'#include "{common.as_posix()}"\n#include "{observation.as_posix()}"'
    probe_header = work / "authored_object_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"),
                         '#include "windows_keyboard_review_observation.h"', references)
    probe = replace_once(probe, "    if (scan & 0xff00u) parameters |= 1u << 24u;",
                         "    const bool dedicatedNavigation = (key >= VK_PRIOR && key <= VK_DOWN) ||\n"
                         "                                     key == VK_INSERT || key == VK_DELETE;\n"
                         "    if ((scan & 0xff00u) || dedicatedNavigation) parameters |= 1u << 24u;")
    probe = replace_once(probe, '      result["frame"] = context->FrameCount;',
                         PANEL_OBSERVATION + '      result["frame"] = context->FrameCount;')
    if keyboard_probe:
        probe = keyboard_probe(probe)
    probe_header.write_text(docking_headers(probe), encoding="utf-8")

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
                       f'#include <imgui_stdlib.h>\n#include "{common.as_posix()}"')
    gui = replace_once(gui, "  ImGui::NewFrame();",
                       "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    for expr, label in [
        ('ImGui::BeginMenu("File")', "File menu"),
        ('ImGui::MenuItem("Open Project…", nullptr, false, projectIdle)', "Open Project menu"),
        ('ImGui::MenuItem("Save Project As…", nullptr, false, canSaveProject)', "Save Project As menu"),
        ('ImGui::InputText("##ReviewProjectFilePath", &reviewProjectFilePathInput_)', "Review project path"),
        ("ImGui::Button(submitLabel)", "Submit project path"),
    ]:
        gui = replace_once(gui, expr, f'keyboard_review_test::ObserveNativeWidget("{label}", {expr})')
    if gui_probe:
        gui = gui_probe(gui)

    controls_path = REPO / "src/utility/ReviewSceneObjectControls.cpp"
    controls = controls_path.read_text(encoding="utf-8")
    wrappers = [references, "#include <imgui_stdlib.h>", "#include <utility>", "namespace authored_object_test {"]
    for name in ("BeginMenu", "MenuItem", "Button", "BeginCombo", "Selectable", "InputText", "InputTextWithHint",
                 "InputTextMultiline", "Checkbox", "CollapsingHeader", "TreeNode"):
        wrappers += [
            f"template<class... Arguments> bool {name}(const char* label, Arguments&&... args) {{",
            f"  return observe(label, ImGui::{name}(label, std::forward<Arguments>(args)...));",
            "}",
        ]
        controls = controls.replace(f"ImGui::{name}(", f"authored_object_test::{name}(")
    controls = "\n".join([*wrappers, "}", controls])
    controls = replace_once(
        controls, 'changed |= ImGui::InputDouble(labels[axis], components + axis, 0.0, 0.0, "%.9g");',
        'changed |= authored_object_test::observe(std::string(scope) + ":" + labels[axis],\n'
        '        ImGui::InputDouble(labels[axis], components + axis, 0.0, 0.0, "%.9g"));',
    )
    dimensions = ('ImGui::InputScalarN("##AuthoredDimensions", ImGuiDataType_Double, draft_.dimensions.data(), 2,\n'
                  '                        nullptr, nullptr, "%.9g")')
    controls = replace_once(controls, dimensions, f"authored_object_test::observeDimensions({dimensions})")
    controls = replace_once(controls, "&draft_.text, {-FLT_MIN, ImGui::GetTextLineHeight() * 5.0f}",
                            "&draft_.text, ImVec2{-FLT_MIN, ImGui::GetTextLineHeight() * 5.0f}")
    sources = [
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
        (controls_path, controls, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/ReviewSceneObjectControls.cpp.obj"),
    ]
    overlay_path, overlay_code, overlay_target = overlay_probe_source(references)
    preview_original = overlay_path.with_name("VideoFramePreview.h")
    preview = work / preview_original.name
    preview.write_text(docking_headers(preview_original.read_text(encoding="utf-8")), encoding="utf-8")
    overlay_code = replace_once(overlay_code, '#include "VideoFramePreview.h"', f'#include "{preview.as_posix()}"')
    camera_media_header = overlay_path.with_name("ReviewCameraMedia.h")
    overlay_code = replace_once(overlay_code, '#include "ReviewCameraMedia.h"',
                                f'#include "{camera_media_header.as_posix()}"')
    if overlay_probe:
        overlay_code = overlay_probe(overlay_code)
    sources.append((overlay_path, overlay_code, overlay_target))
    sources.extend(extra_sources)
    with ThreadPoolExecutor(max_workers=2) as pool:
        jobs = [
            pool.submit(compile_copy, ninja, build, work, path, docking_headers(code), target)
            for path, code, target in sources
        ]
        return link_probe(ninja, build, work, [job.result() for job in jobs])


def nodes(document):
    rows = document.get("authoredSceneObjects", {}).get("nodes", [])
    result = {row["id"]: row for row in rows}
    require(len(result) == len(rows) and all(type(key) is int and key > 0 for key in result),
            "The live project repeated or omitted an authored node identity")
    return result


def assets(document):
    rows = document["authoredSceneObjects"]["assets"]
    result = {row["id"]: row for row in rows}
    require(len(result) == len(rows) and all(result), "The live project repeated or omitted an asset identity")
    return result


def translation(matrix):
    require(len(matrix) == 16, f"Expected a column-major affine transform, got {matrix}")
    return matrix[12:15]


def near(actual, expected, tolerance=1e-6):
    return len(actual) == len(expected) and all(
        math.isclose(value, target, rel_tol=0.0, abs_tol=tolerance)
        for value, target in zip(actual, expected, strict=True)
    )


def one_node(collection, node_id):
    return next(row for row in collection if row["id"] == node_id)


class Author:
    def __init__(self, editor):
        self.editor = editor
        self.telemetry = editor.work / "scene-objects.telemetry.json"

    def ui(self):
        return self.editor.keyboard("wait", frames=2)

    def snapshot(self):
        self.editor.keyboard("telemetry", path=str(self.telemetry))
        return json.loads(self.telemetry.read_bytes())

    def wait(self, name, predicate, timeout=20):
        def find():
            document = self.snapshot()
            scene_state = document.get("authoredSceneObjects")
            if scene_state is None:
                return None
            require(not scene_state["status"], f"{name}: {scene_state['status']}")
            return document if predicate(document) else None
        return self.editor.wait(name, find, timeout=timeout)

    def widget(self, selector):
        def find():
            widgets = self.ui().get("nativeWidgets", {})
            selected = [value for label, value in widgets.items() if selector(label)]
            require(len(selected) <= 1, "The native widget selector matched multiple items")
            return selected[0] if selected else None
        return self.editor.wait("the visible authored-object control", find, timeout=10)

    def click(self, label):
        return self.click_matching(lambda value: value == label)

    def click_matching(self, predicate):
        position = self.widget(predicate)
        return self.editor.keyboard("click", position=[round(axis) for axis in position])

    def enter(self, label, value, *, multiline=False):
        self.click(label)
        state = self.ui()
        require(state["wantTextInput"], f"{label} did not receive native text focus")
        self.editor.keys("Ctrl", "A")
        if multiline:
            for index, line in enumerate(str(value).split("\n")):
                if index:
                    self.editor.keys("Enter")
                if line:
                    self.editor.keyboard("text", text=line)
            self.editor.keys("Tab")
        else:
            self.editor.keyboard("text", text=str(value))
            self.editor.keys("Enter")

    def axes(self, scope, position):
        for label, coordinate in zip("XYZ", position, strict=True):
            self.enter(f"{scope}:{label}", coordinate)

    def file_dialog(self, menu, path):
        self.click("File menu")
        self.click(menu)
        self.enter("Review project path", path)
        self.click("Submit project path")

    def create(self, kind, path=None):
        before = set(nodes(self.snapshot()))
        self.click("Create")
        self.click(kind.capitalize())
        if path is not None:
            self.enter("##AuthoredAssetPath", path)
        result = self.wait(
            f"native Create {kind}", lambda doc:
            len(nodes(doc)) == len(before) + 1 and any(
                node_id not in before and row["kind"] == kind for node_id, row in nodes(doc).items()
            ),
        )
        new, = set(nodes(result)) - before
        return new

    def select(self, name, kind):
        self.click_matching(lambda label: label.startswith(f"{name}   ·   {kind.capitalize()}"))

    def edit(self, node_id, *, name=None, position=None, text=None, dimensions=None, point_offset=None):
        if name is not None:
            self.enter("##AuthoredName", name)
        if position is not None:
            self.axes("AuthoredPosition", position)
        if text is not None:
            self.enter("##AuthoredText", text, multiline=True)
        if dimensions is not None:
            self.enter("Authored width", dimensions[0])
            self.enter("Authored height", dimensions[1])
        if point_offset is not None:
            self.axes("AuthoredPointOffset", point_offset)
        self.click("Apply object edits")
        return self.wait(
            f"committed properties of object {node_id}",
            lambda doc: (
                node_id in nodes(doc)
                and (name is None or nodes(doc)[node_id]["name"] == name)
                and (position is None or near(translation(nodes(doc)[node_id]["localTransform"]), position))
                and (text is None or nodes(doc)[node_id]["text"] == text)
                and (dimensions is None or near(nodes(doc)[node_id]["dimensions"], dimensions))
                and (point_offset is None or (
                    len(nodes(doc)[node_id]["vertices"]) == 1 and near(nodes(doc)[node_id]["vertices"][0], point_offset)
                ))
            ),
        )

    def duplicate(self, source_id):
        old = nodes(self.snapshot())
        self.click("Duplicate object")
        duplicate = self.wait(
            f"native duplicate of model {source_id}",
            lambda doc: len(nodes(doc)) == len(old) + 1 and any(
                item_id not in old and row["asset"] == old[source_id]["asset"]
                and row["localTransform"] == old[source_id]["localTransform"]
                for item_id, row in nodes(doc).items()
            ),
        )
        node_id, = set(nodes(duplicate)) - set(old)
        return node_id

    def capture(self, name, visible, missing=()):
        def find():
            state = self.ui()
            overlay = state.get("authoredOverlay", {}).get("nodes", {})
            return state if all(str(item) in overlay for item in visible) and not any(
                str(item) in overlay for item in missing
            ) else None
        layout = self.editor.wait(f"native scene overlay for {name}", find, timeout=15)
        target = self.editor.capture(name + ".png")
        receipt = target.with_suffix(".png.capture.json")
        self.editor.wait("authored object screenshot receipt", receipt.is_file, timeout=15)
        require(json.loads(receipt.read_bytes())["includesUi"], "The authored overlay was omitted from the screenshot")
        return RenderWitness(target, layout)


class RenderWitness:
    def __init__(self, path, layout):
        self.path = path
        self.overlay = layout["authoredOverlay"]["nodes"]
        self.viewport = layout["authoredOverlay"]["viewport"]
        with Image.open(path) as source:
            self.pixels = source.convert("RGB")
        self.scale_x = self.pixels.width / layout["nativeClientSize"][0]
        self.scale_y = self.pixels.height / layout["nativeClientSize"][1]

    def screen_pixel(self, position):
        x, y = position
        return round(x * self.scale_x), round(y * self.scale_y)

    def sample(self, position):
        return self.pixels.getpixel(self.screen_pixel(position))

    def near_color(self, position, color, radius=2, tolerance=34):
        x, y = self.screen_pixel(position)
        region = self.pixels.crop((x - radius, y - radius, x + radius + 1, y + radius + 1))
        return any(max(abs(value - target) for value, target in zip(pixel, color, strict=True)) <= tolerance
                   for pixel in rgb_pixels(region))

    def text_pixels(self, lo, hi):
        a = self.screen_pixel(lo)
        b = self.screen_pixel(hi)
        region = self.pixels.crop((*a, *b))
        return sum(min(pixel) > 176 and max(pixel) - min(pixel) < 47 for pixel in rgb_pixels(region))


def rgb_pixels(image):
    raw = image.tobytes()
    return zip(raw[0::3], raw[1::3], raw[2::3], strict=True)


def interpolate(a, b, weight):
    return tuple(left + (right - left) * weight for left, right in zip(a, b, strict=True))


def quad_position(corners, u, v):
    return interpolate(interpolate(corners[0], corners[1], u), interpolate(corners[3], corners[2], u), v)


def viewport_tint(channels):
    def encode(channel):
        linear = channel / 255.0
        srgb = 12.92 * linear if linear <= 0.0031308 else 1.055 * linear ** (1 / 2.4) - 0.055
        return round(srgb * 255)
    return tuple(map(encode, channels))


def overlay_point(witness, node_id):
    row = witness.overlay[str(node_id)]
    require(witness.near_color(row["point"], viewport_tint(row["tint"])), f"No actual point pixels for node {node_id}")
    return row


def overlay_line(witness, node_id):
    row = witness.overlay[str(node_id)]
    require(len(row["lines"]) == 2, "The three-vertex line did not submit two viewport segments")
    for endpoints in row["lines"]:
        require(witness.near_color(interpolate(*endpoints, 0.5), viewport_tint(row["tint"])),
                f"The screenshot lacks the authored line segment {endpoints}")
    return row


def overlay_image(witness, node_id):
    row = witness.overlay[str(node_id)]
    sample_points = [quad_position(row["quad"], u, v) for v in (0.25, 0.75) for u in (0.25, 0.75)]
    pixels = [witness.sample(point) for point in sample_points]
    require(all(max(abs(a - b) for a, b in zip(pixel, expected, strict=True)) <= 36
                for pixel, expected in zip(pixels, IMAGE_COLORS, strict=True)),
            f"The positioned image's asymmetric source colors were not drawn correctly: {pixels}")
    return sample_points


def overlay_sign(witness, node_id):
    row = witness.overlay[str(node_id)]
    require(row["text"] == SIGN_TEXT, "The viewport submitted different world-sign text")
    points = row["quad"]
    lo, hi = quad_position(points, 0.07, 0.1), quad_position(points, 0.93, 0.9)
    require(hi[0] - lo[0] >= 22 and hi[1] - lo[1] >= 7 and witness.text_pixels(lo, hi) >= 20,
            "The world sign's perspective quad lacked visible glyph pixels")


def overlay_note(witness, node_id):
    row = overlay_point(witness, node_id)
    require(row["text"] == NOTE_TEXT, "The viewport submitted different multiline note text")
    lo, hi = row["textBounds"]
    middle = (lo[1] + hi[1]) / 2
    require(
        witness.text_pixels((lo[0] + 4, lo[1] + 4), (hi[0] - 4, middle)) >= 15
        and witness.text_pixels((lo[0] + 4, middle), (hi[0] - 4, hi[1] - 4)) >= 15,
        "The positioned note lacked visible glyphs on both authored lines",
    )


def check_visible_objects(witness, ids):
    overlay_point(witness, ids["point"])
    overlay_line(witness, ids["line"])
    overlay_sign(witness, ids["sign"])
    image_samples = overlay_image(witness, ids["image"])
    overlay_note(witness, ids["note"])
    footprints = {}
    for key in ("mesh", "meshCopy", "bim", "bimCopy"):
        sample = witness.overlay[str(ids[key])]["modelSample"]
        color = witness.sample(sample)
        require(color[1] > color[0] + 10 and color[2] > color[0] + 15,
                f"Expected teal geometry at the projected {key} fixture point, sampled {color} at {sample}")
        footprints[key] = {"screenPoint": sample, "sampleRgb": color}
    require(math.dist(footprints["mesh"]["screenPoint"], footprints["meshCopy"]["screenPoint"]) >= 20
            and math.dist(footprints["bim"]["screenPoint"], footprints["bimCopy"]["screenPoint"]) >= 20,
            "Source reuse did not produce two visibly distinct placements for each model")
    return {"imageSamplePoints": image_samples, "modelFootprints": footprints}


def create_line(author):
    line = author.create("polyline")
    initial = nodes(author.snapshot())[line]["vertices"]
    require(len(initial) == 2 and initial[0] != initial[1], "A newly authored polyline did not begin with a usable segment")
    author.click("##AuthoredVertex")
    author.click_matching(lambda label: label.startswith("2  ·"))
    author.axes("AuthoredVertexPosition", initial[0])
    require("Apply object edits" not in author.ui().get("nativeWidgets", {}),
            "The native inspector accepted two consecutive identical vertices")
    require(nodes(author.snapshot())[line]["vertices"] == initial, "An invalid line draft was committed")
    author.axes("AuthoredVertexPosition", LINE_VERTICES[1])
    author.click("Add vertex")
    author.axes("AuthoredVertexPosition", LINE_VERTICES[2])
    author.edit(line, name=LINE_NAME, position=LINE_ORIGIN)
    authored = nodes(author.snapshot())[line]["vertices"]
    require(len(authored) == len(LINE_VERTICES) and all(near(a, b) for a, b in zip(authored, LINE_VERTICES, strict=True)),
            f"The three authored line vertices were not retained: {authored}")
    return line


def create_models(author, paths):
    mesh = author.create("model", paths["mesh"])
    author.edit(mesh, name=MESH_NAME, position=MESH_ORIGIN)
    mesh_copy = author.duplicate(mesh)
    author.edit(mesh_copy, name=MESH_COPY_NAME, position=MESH_COPY_ORIGIN)
    bim = author.create("model", paths["bim"])
    author.edit(bim, name=BIM_NAME, position=BIM_ORIGIN)
    bim_copy = author.duplicate(bim)
    author.edit(bim_copy, name=BIM_COPY_NAME, position=BIM_COPY_ORIGIN)
    return {"mesh": mesh, "meshCopy": mesh_copy, "bim": bim, "bimCopy": bim_copy}


def assert_history(author, label, predicate):
    return author.wait(label, lambda doc: predicate(nodes(doc)))


def author_objects(author, paths):
    point = author.create("point")
    author.edit(point, name=POINT_NAME, position=POINT_START, point_offset=POINT_OFFSET)
    line = create_line(author)
    sign = author.create("sign")
    author.edit(sign, name=SIGN_NAME, position=SIGN_ORIGIN, text=SIGN_TEXT, dimensions=SIGN_DIMENSIONS)
    image = author.create("image", paths["image"])
    author.edit(image, name=IMAGE_NAME, position=IMAGE_ORIGIN, dimensions=IMAGE_DIMENSIONS)
    note = author.create("note")
    author.edit(note, name=NOTE_NAME, position=NOTE_ORIGIN, text=NOTE_TEXT)
    model_ids = create_models(author, paths)
    opened = {"point": point, "line": line, "sign": sign, "image": image, "note": note, **model_ids}

    # A parent-only change preserves the current world position and rewrites
    # the local translation relative to the selected parent.
    author.select(LINE_NAME, "polyline")
    author.click("##AuthoredParent")
    author.click(f"{POINT_NAME} ({point})")
    child_position = tuple(world - parent for world, parent in zip(LINE_ORIGIN, POINT_START, strict=True))
    author.click("Apply object edits")
    reparented = assert_history(author, "native reparent preserves the current world placement", lambda scene:
                                scene[line]["parent"] == point and near(translation(scene[line]["localTransform"]), child_position))
    require(near(translation(nodes(reparented)[line]["worldTransform"]), LINE_ORIGIN),
            "The native parent change did not keep the line at its authored world position")

    author.select(POINT_NAME, "point")
    moved = author.edit(point, position=POINT_MOVED)
    delta = tuple(new - old for new, old in zip(POINT_MOVED, POINT_START, strict=True))
    expected_child_world = tuple(origin + shift for origin, shift in zip(LINE_ORIGIN, delta, strict=True))
    require(near(translation(nodes(moved)[line]["worldTransform"]), expected_child_world), "Moving a parent did not move its child line")

    before_hide = author.capture("visible-point-and-line", (point, line))
    old_point = overlay_point(before_hide, point)
    old_line = overlay_line(before_hide, line)
    author.click("Visible")
    author.click("Apply object edits")
    assert_history(author, "hidden parent and effectively hidden child", lambda scene:
                   not scene[point]["visible"] and not scene[line]["effectiveVisible"] and scene[line]["visible"])
    hidden = author.capture("hidden-point-and-line", (sign,), (point, line))
    require(not hidden.near_color(old_point["point"], viewport_tint(old_point["tint"]), tolerance=27),
            "The viewport still painted the hidden point")
    require(all(not hidden.near_color(interpolate(*segment, 0.5), viewport_tint(old_line["tint"]), tolerance=27)
                for segment in old_line["lines"]), "The viewport still painted the hidden child line")
    author.click("Undo object edit")
    assert_history(author, "visibility undo", lambda scene: scene[point]["visible"] and scene[line]["effectiveVisible"])
    author.click("Redo object edit")
    assert_history(author, "visibility redo", lambda scene: not scene[point]["visible"] and not scene[line]["effectiveVisible"])
    author.click("Undo object edit")
    assert_history(author, "restored parent visibility", lambda scene: scene[point]["visible"] and scene[line]["effectiveVisible"])

    author.select(IMAGE_NAME, "image")
    image_before = nodes(author.snapshot())[image]
    visible_image = author.capture("visible-reference-image", (image,))
    image_samples = overlay_image(visible_image, image)
    author.click("Delete object")
    assert_history(author, "native delete removes only the image node", lambda scene:
                   image not in scene and set(scene) == set(opened.values()) - {image})
    deleted_image = author.capture("deleted-reference-image", (sign,), (image,))
    require(not all(deleted_image.near_color(p, rgb, tolerance=27)
                    for p, rgb in zip(image_samples, IMAGE_COLORS, strict=True)),
            "Deleting the image did not remove its pixels from the viewport")
    author.click("Undo object edit")
    assert_history(author, "native undo restores the same image identity", lambda scene:
                   image in scene and scene[image]["asset"] == image_before["asset"])
    author.click("Redo object edit")
    assert_history(author, "native redo removes the same image", lambda scene: image not in scene)
    author.click("Undo object edit")
    restored = assert_history(author, "native undo restores the image object for saving", lambda scene:
                              image in scene and scene[image]["name"] == IMAGE_NAME and scene[image]["visible"])
    return opened, restored, {"hidden": str(hidden.path), "deleted": str(deleted_image.path)}


def verify_live_scene(document, ids, paths, fingerprints):
    collection = nodes(document)
    require(set(collection) == set(ids.values()) and len(collection) == 9, "The complete mixed project has unexpected node IDs")
    require(all(row["visible"] and row["effectiveVisible"] and row["runtimeState"] == "Ready"
                for row in collection.values()), f"Authored runtime object unavailable: {collection}")
    expected_names = {
        "point": POINT_NAME, "line": LINE_NAME, "sign": SIGN_NAME, "image": IMAGE_NAME, "note": NOTE_NAME,
        "mesh": MESH_NAME, "meshCopy": MESH_COPY_NAME, "bim": BIM_NAME, "bimCopy": BIM_COPY_NAME,
    }
    for key, name in expected_names.items():
        require(collection[ids[key]]["name"] == name, f"Unexpected name for {key}")
    require(collection[ids["sign"]]["text"] == SIGN_TEXT and collection[ids["note"]]["text"] == NOTE_TEXT,
            "The authoring view lost exact sign or multiline note text")
    require(near(collection[ids["sign"]]["dimensions"], SIGN_DIMENSIONS)
            and near(collection[ids["image"]]["dimensions"], IMAGE_DIMENSIONS), "Authored local dimensions changed")
    require(len(collection[ids["point"]]["vertices"]) == 1
            and near(collection[ids["point"]]["vertices"][0], POINT_OFFSET), "Local point geometry changed")
    line = collection[ids["line"]]
    require(line["parent"] == ids["point"] and len(line["vertices"]) == len(LINE_VERTICES)
            and all(near(a, b) for a, b in zip(line["vertices"], LINE_VERTICES, strict=True)),
            "Reparenting or replay changed the line's node-local geometry")
    expected_world = {
        "point": POINT_MOVED,
        "line": tuple(origin + final - start for origin, final, start in zip(LINE_ORIGIN, POINT_MOVED, POINT_START, strict=True)),
        "sign": SIGN_ORIGIN, "image": IMAGE_ORIGIN, "note": NOTE_ORIGIN,
        "mesh": MESH_ORIGIN, "meshCopy": MESH_COPY_ORIGIN, "bim": BIM_ORIGIN, "bimCopy": BIM_COPY_ORIGIN,
    }
    for key, world in expected_world.items():
        require(near(translation(collection[ids[key]]["worldTransform"]), world), f"Incorrect world placement of {key}")
    resource = assets(document)
    require(len(resource) == 3, "Duplicate tool published extra source assets")
    for key, kind in [("mesh", "gltf"), ("bim", "bim"), ("image", "image")]:
        row = collection[ids[key]]
        asset = resource[row["asset"]]
        require(asset["kind"] == kind and asset["sha256"] == fingerprints[key]["sha256"]
                and Path(asset["path"]).resolve() == paths[key].resolve(), f"Incorrect project asset for {key}")
        if key == "image":
            require((asset["width"], asset["height"]) == IMAGE_PIXELS, "Decoded image source dimensions changed")
        else:
            copy = collection[ids[key + "Copy"]]
            require(row["asset"] == copy["asset"] and row["id"] != copy["id"]
                    and row["localTransform"] != copy["localTransform"], f"{key} instances are not independent")
    require(collection[ids["mesh"]]["graphNode"] != collection[ids["meshCopy"]]["graphNode"],
            "The imported glTF instances share a single runtime occurrence")


def verify_saved_project(path, ids, paths, fingerprints, live):
    document = json.loads(path.read_bytes())
    require(document["format"] == "VulkanSceneRendererReviewProject" and document["version"] == 10,
            "The native save did not publish version 10 authored scene objects")
    verify_measurements(document)
    primary, = document["sources"]
    require((path.parent / primary["path"]).resolve() == paths["base"].resolve()
            and primary["fingerprint"] == fingerprints["base"], "The primary review source changed")
    saved = document["sceneObjects"]
    require({row["id"] for row in saved["nodes"]} == set(ids.values()), "Saved project returned different authored identities")
    for row in saved["nodes"]:
        observation = nodes(live)[row["id"]]
        require(all(row[key] == observation[key] for key in
                    ("name", "kind", "visible", "parent", "asset", "localTransform", "vertices", "text", "dimensions")),
                f"The saved project did not preserve the committed fields of node {row['id']}")
    for asset in saved["assets"]:
        key = {"gltf": "mesh", "bim": "bim", "image": "image"}[asset["kind"]]
        require((path.parent / asset["path"]).resolve() == paths[key].resolve()
                and not Path(asset["path"]).is_absolute() and asset["fingerprint"] == fingerprints[key],
                f"Saved asset reference for {key} is not relative and content-bound")
    require(set(saved) == {"assets", "nodes"}, "Transient object controls leaked into the authored project format")
    return document


def verify_loaded(author, name, require_objects):
    def find():
        state = author.snapshot()
        report = state.get("reviewProject", {})
        if not report.get("path") or Path(report["path"]).name != name:
            return None
        if require_objects and not nodes(state):
            return None
        return state
    return author.editor.wait(f"native editor opened project {name}", find, timeout=30)


def open_editor(probe, work, name, options, environment, operation):
    editor = CaptureEditor(probe, work / name, environment, options)
    try:
        result = operation(Author(editor))
        editor.close()
        return result
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)


def exercise(probe, work, paths, fingerprints, seed):
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    environment = {
        **os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
        "VK_LOADER_LAYERS_DISABLE": "~implicit~",
    }
    common = [
        "--hidden", "--validation", "--width", "1440", "--height", "1440", "--msaa", "1",
        "--no-taa", "--no-bloom", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
        "--render-technique", "deferred-raster", "--sky", "plain",
        "--asset-cache-dir", str(work / "cache"),
        "--camera-position", *map(str, CAMERA), "--camera-target", "0", "0", "0", "--camera-fov", "43",
    ]
    saved = seed.parent / "authored-review.vsrproject"
    resaved = seed.parent / "reopened-review.vsrproject"

    def author_scene(author):
        state = verify_loaded(author, seed.name, require_objects=False)
        require(not nodes(state), "The legacy project unexpectedly included authored objects")
        ids, final, histories = author_objects(author, paths)
        verify_live_scene(final, ids, paths, fingerprints)
        preview = author.capture("authored-project-before-save", ids.values())
        visuals = check_visible_objects(preview, ids)
        author.select(IMAGE_NAME, "image")
        author.enter("##AuthoredName", "Unapplied inspector draft")
        require(nodes(author.snapshot())[ids["image"]]["name"] == IMAGE_NAME,
                "An uncommitted inspector draft changed the live project")
        author.file_dialog("Save Project As menu", saved)
        author.editor.wait("authored scene saved by the native File menu", saved.is_file, timeout=20)
        saved_document = verify_saved_project(saved, ids, paths, fingerprints, final)
        return ids, saved_document, {
            "screenshot": str(preview.path), "visuals": visuals, "historyScreenshots": histories,
        }

    ids, baseline, author_result = open_editor(
        probe, work, "author", [*common, "--review-project", str(seed),
                                "--review-recovery-dir", str(work / "author-recovery")],
        environment, author_scene,
    )
    write_json(work / "author-results.json", author_result)

    def reopen_scene(author):
        author.ui()
        author.file_dialog("Open Project menu", saved)
        verify_loaded(author, saved.name, require_objects=True)
        final = author.wait("reopened authored assets ready for drawing", lambda doc:
                            set(nodes(doc)) == set(ids.values())
                            and all(row["runtimeState"] == "Ready" for row in nodes(doc).values())
                            and all(nodes(doc)[ids[key]].get("graphNode") is not None for key in ("mesh", "meshCopy")))
        verify_live_scene(final, ids, paths, fingerprints)
        reopened = author.capture("reopened-authored-project", ids.values())
        visuals = check_visible_objects(reopened, ids)
        author.file_dialog("Save Project As menu", resaved)
        author.editor.wait("reopened project saved through the native File menu", resaved.is_file, timeout=20)
        round_trip = verify_saved_project(resaved, ids, paths, fingerprints, final)
        require(round_trip["sceneObjects"] == baseline["sceneObjects"] and round_trip["measurements"] == baseline["measurements"],
                "The revised project changed authored IDs, assets, placement, or the typed measurement")
        return {"screenshot": str(reopened.path), "visuals": visuals, "build": final["build"], "gpu": final["gpu"]}

    reopened_result = open_editor(
        probe, work, "reopen", [*common, "--model", str(paths["base"]),
                                "--review-recovery-dir", str(work / "reopen-recovery")],
        environment, reopen_scene,
    )
    verify_fixtures(paths, fingerprints, seed)
    return {
        "sceneObjectIds": ids, "sourceFingerprints": fingerprints, "savedProject": str(saved),
        "reopenedProject": str(resaved), "author": author_result, "reopen": reopened_result,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--probe-exe", type=Path, help="Reuse a matching private editor probe executable")
    parser.add_argument("--fixture-only", action="store_true", help="Prepare and check fixtures without starting the editor")
    parser.add_argument("--expected-revision")
    args = parser.parse_args()
    if not args.fixture_only and not args.build_dir:
        parser.error("--build-dir is required for the native editor test")
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="review-scene-objects-", dir=args.output_dir.resolve()))
    print(f"Native authored object evidence {work}", flush=True)
    paths, fingerprints, seed = fixtures(work)
    verify_fixtures(paths, fingerprints, seed)
    if args.fixture_only:
        result = {"legacyProject": str(seed), "sourceFingerprints": fingerprints}
    else:
        build = args.build_dir.resolve(strict=True)
        probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
        result = exercise(probe, work, paths, fingerprints, seed)
        if args.expected_revision:
            require(result["reopen"]["build"]["revision"] == args.expected_revision, "The editor did not match the requested revision")
        result["probeExecutable"] = str(probe)
    write_json(work / "results.json", result)
    print("Authored project object regression passed", flush=True)


if __name__ == "__main__":
    main()

"""Verify reviewed light intensity edits in the real Windows editor."""

import argparse
import hashlib
import json
import os
from pathlib import Path
from tempfile import mkdtemp

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from light_editor_history_runtime import PUNCTUAL, fixture
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja, verify_validation


PANEL = "Assistant Surfaces"
TAB = "Light editor"
DRAFT = "Proposed intensity"
PREVIEW = "Preview change"
REVISE = "Revise preview"
APPLY = "Apply change"
REJECT = "Reject preview"
KEY_NODE = 1
FILL_NODE = 2

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace assistant_light_test {
inline nlohmann::json editorCommand;
inline nlohmann::json controls;
inline int frame{};
}
"""

EDITOR_COMMANDS = r"""
  if (!assistant_light_test::editorCommand.is_null()) {
    const auto command = std::exchange(assistant_light_test::editorCommand, nlohmann::json{});
    const auto kind = command.at("action").get<std::string>();
    if (kind == "assistant-light-load") {
      const auto path = command.at("path").get<std::string>();
      subs_.guiManager->queueModelLoadRequest(path, 1.0f, path);
    } else if (kind == "assistant-light-apply-id") {
      (void)handleAssistantLightEdit({container::ui::assistant::LightIntensityActionKind::Apply,
                                     command.at("proposalId").get<uint64_t>()});
    } else if (kind == "assistant-light-manual-edit") {
      auto& manager = *subs_.lightingManager;
      const auto snapshot = manager.lightEditSnapshot(manager.selectedEditableLightId());
      if (!snapshot.available) throw std::runtime_error("No editable light selected for the control edit.");
      LightEditRequest edit{.target = snapshot.target};
      edit.patch.fields = LightEditFieldBit(LightEditField::Intensity);
      edit.patch.values.intensity = command.at("intensity").get<float>();
      subs_.guiManager->queueLightEditRequest(std::move(edit));
    } else if (kind == "assistant-light-select") {
      const auto sourceNode = command.at("sourceNode").get<int>();
      const auto bindings = subs_.sceneManager->authoredPointLightBindings();
      const auto selected = std::ranges::find_if(bindings, [sourceNode](const auto& binding) {
        return binding.sourceNode == sourceNode;
      });
      if (selected == bindings.end()) throw std::runtime_error("No authored fixture light for the requested node.");
      selectLightForEditing({EditableLightType::Point, EditableLightSource::Imported,
                             static_cast<uint32_t>(selected - bindings.begin())});
    } else if (kind == "assistant-light-delete-target") {
      const auto sourceNode = command.at("sourceNode").get<int>();
      std::optional<uint32_t> target;
      for (uint32_t node = 0; node < sceneGraph_.nodeCount(); ++node) {
        const auto* entry = sceneGraph_.getNode(node);
        if (entry && entry->sourceNodeIndex == sourceNode && !sceneGraph_.isNodeRetired(node)) {
          target = node;
          break;
        }
      }
      if (!target) throw std::runtime_error("No active fixture scene node to retire.");
      subs_.guiManager->queueSceneNodeAuthoringRequest(
          {container::ui::SceneNodeAuthoringAction::DeleteSubtree, sceneGraph_.identity(),
           *target, {}, sceneGraph_.nodeIncarnation(*target)});
    }
  }
"""

PROPOSAL_OBSERVATION = r"""
    if (id == "light-edit") {
      assistant_light_test::frame = ImGui::GetFrameCount();
      auto& result = assistant_light_test::controls;
      result = {{"model", surface.dataModel}, {"fields", nlohmann::json::object()},
                {"docked", ImGui::IsWindowDocked()}};
      const auto record = [&](const auto& self, const Component& component) -> void {
        const auto* resolved = store.resolve(surface, component.value);
        result["fields"][component.id] = {{"label", component.label},
            {"value", resolved ? *resolved : nlohmann::json(nullptr)},
            {"unit", component.unit.value_or("")}, {"enabled", component.enabled}};
        for (const auto& child : component.children) self(self, surface.components.at(child));
      };
      if (const auto root = surface.components.find("root"); root != surface.components.end())
        record(record, root->second);
    }
"""


def build_probe(build, work):
    ninja = release_ninja(build)
    observation = work / "assistant_light_observation.h"
    observation.write_text(OBSERVATION, encoding="utf-8")
    references = f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{observation.as_posix()}"'
    probe_header = work / "assistant_light_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"),
                         '#include "windows_keyboard_review_observation.h"', references)
    probe = replace_once(probe, '    } else if (action_ == "diagnostics-size") {',
                         '    } else if (action_.starts_with("assistant-light-")) {\n'
                         '      assistant_light_test::editorCommand = *command_;\n'
                         '    } else if (action_ == "diagnostics-size") {')
    probe = replace_once(probe, '      result["frame"] = context->FrameCount;',
                         '      if (assistant_light_test::frame == context->FrameCount)\n'
                         '        result["lightProposal"] = assistant_light_test::controls;\n'
                         '      result["frame"] = context->FrameCount;')
    probe_header.write_text(probe, encoding="utf-8")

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

    frontend_path = REPO / "src/renderer/core/RendererFrontend.cpp"
    frontend = f'#include "{observation.as_posix()}"\n' + frontend_path.read_text(encoding="utf-8")
    frontend = replace_once(frontend, "  refreshLightEditInspector();",
                            EDITOR_COMMANDS + "  refreshLightEditInspector();")

    gui_path = REPO / "src/utility/GuiManager.cpp"
    gui = replace_once(gui_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                       "#include <imgui_stdlib.h>\n" + references)
    gui = replace_once(gui, "  ImGui::NewFrame();",
                       "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    for expression, label in (
        ('ImGui::BeginMenu("View")', "View menu"),
        ("ImGui::MenuItem(kAssistantSurfacesWindow, nullptr, assistantSurfacesVisible_)", PANEL),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')

    host_path = REPO / "src/utility/GuiManagerA2ui.cpp"
    host = replace_once(host_path.read_text(encoding="utf-8"), "#include <imgui_stdlib.h>",
                        "#include <imgui_stdlib.h>\n" + references)
    expression = f'ImGui::BeginTabItem("{TAB}")'
    host = replace_once(host, expression, f'keyboard_review_test::ObserveNativeWidget("{TAB}", {expression})')

    panel_path = REPO / "src/utility/A2uiPanel.cpp"
    panel = replace_once(panel_path.read_text(encoding="utf-8"), "#include <imgui_internal.h>",
                         "#include <imgui_internal.h>\n" + references)
    button = 'ImGui::Button("##activate", ImVec2{std::min(width, labelWidth + 2 * style.FramePadding.x), 0})'
    panel = replace_once(panel, button,
                         f"keyboard_review_test::ObserveNativeWidget(component.label, {button})")
    field = 'ImGui::InputText("##number", &draft)'
    panel = replace_once(panel, field, f"keyboard_review_test::ObserveNativeWidget(component.label, {field})")
    panel = replace_once(panel, "  for (const auto& [id, surface] : store.surfaces()) {",
                         "  for (const auto& [id, surface] : store.surfaces()) {\n" + PROPOSAL_OBSERVATION)

    sources = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (frontend_path, frontend, "src/CMakeFiles/VulkanSceneRenderer_renderer.dir/renderer/core/RendererFrontend.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
        (host_path, host, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManagerA2ui.cpp.obj"),
        (panel_path, panel, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/A2uiPanel.cpp.obj"),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, *source) for source in sources])


def scene_fixture(path, key, fill):
    fixture(path, intensity=key)
    model = json.loads(path.read_bytes())
    model["extensions"][PUNCTUAL]["lights"].append(
        {"type": "point", "color": [0.2, 0.5, 1.0], "intensity": fill, "range": 8})
    model["nodes"].append(
        {"name": "Fill owner", "translation": [1.25, 1, 3], "extensions": {PUNCTUAL: {"light": 1}}})
    model["scenes"][0]["nodes"].append(FILL_NODE)
    path.write_text(json.dumps(model, indent=2) + "\n", encoding="utf-8")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def native_state(editor, name):
    file = editor.work / f"{name}.telemetry.json"
    editor.keyboard("telemetry", path=str(file))
    return json.loads(file.read_bytes())


def light_values(state):
    telemetry = state["lightEdits"]
    assert not telemetry["truncated"] and not telemetry["error"], telemetry
    return {row["sourceNode"]: row["intensity"] for row in telemetry["lights"]
            if row["source"] == 1 and row["type"] == 1}


def assert_native(state, values, undo, redo):
    assert light_values(state) == values, state["lightEdits"]
    assert state["sceneEditHistory"] == {"undo": undo, "redo": redo}, state["sceneEditHistory"]


def click(editor, label):
    def visible():
        return editor.keyboard("wait", frames=2).get("nativeWidgets", {}).get(label)

    position = editor.wait(f"visible native widget {label}", visible, timeout=15)
    editor.keyboard("click", position=[round(coordinate) for coordinate in position])


def toggle_panel(editor):
    click(editor, "View menu")
    click(editor, PANEL)


def open_tab(editor):
    click(editor, TAB)
    return editor.wait("light proposal controls", lambda: editor.keyboard("wait", frames=2).get("lightProposal"),
                       timeout=15)


def proposal_state(editor):
    state = editor.keyboard("wait", frames=3)
    assert "lightProposal" in state, state
    return state


def set_proposal(editor, amount, action=PREVIEW):
    editor.enter(DRAFT, amount, commit="Enter")
    click(editor, action)
    return proposal_state(editor)


def displayed_diff(state):
    proposal = state["lightProposal"]
    fields = {field["label"]: field for field in proposal["fields"].values() if field["label"]}
    before, after = fields["Before"], fields["After"]
    assert before["unit"] and before["unit"] == after["unit"], fields
    captured = proposal["model"]["proposal"]
    before_value, after_value = float(before["value"]), float(after["value"])
    assert before_value == captured["startingContext"]["intensity"]
    assert after_value == captured["intensityAfter"]
    assert before["unit"] == captured["startingContext"]["unit"]
    assert fields[APPLY]["enabled"], fields
    return {"before": before_value, "after": after_value, "unit": before["unit"],
            "proposalId": captured["id"], "target": captured["startingContext"]["target"]}


def no_apply(state):
    fields = state["lightProposal"]["fields"]
    assert not any(field["label"] == APPLY and field["enabled"] for field in fields.values()), fields
    assert APPLY not in state.get("nativeWidgets", {}), state


def verify_editor(editor, original, replacement):
    original_values = {KEY_NODE: 18.0, FILL_NODE: 9.0}
    replacement_values = {KEY_NODE: 7.0, FILL_NODE: 3.0}
    editor.keyboard("assistant-light-select", sourceNode=KEY_NODE)
    baseline = native_state(editor, "before")
    assert_native(baseline, original_values, 0, 0)
    toggle_panel(editor)
    opened = open_tab(editor)
    assert opened["docked"], opened

    preview = displayed_diff(set_proposal(editor, 36))
    assert (preview["before"], preview["after"]) == (18, 36), preview
    revised = displayed_diff(set_proposal(editor, 42, REVISE))
    assert (revised["before"], revised["after"]) == (18, 42), revised
    assert revised["proposalId"] != preview["proposalId"] and revised["target"] == preview["target"], revised
    assert_native(native_state(editor, "preview-only"), original_values, 0, 0)
    screenshot = editor.capture("assistant-light-preview.png")
    click(editor, REJECT)
    no_apply(proposal_state(editor))
    assert_native(native_state(editor, "rejected"), original_values, 0, 0)

    accepted = displayed_diff(set_proposal(editor, 33))
    click(editor, APPLY)
    no_apply(proposal_state(editor))
    values = {**original_values, KEY_NODE: accepted["after"]}
    applied = native_state(editor, "applied")
    assert_native(applied, values, 1, 0)
    assert applied["lightEdits"]["commits"] == baseline["lightEdits"]["commits"] + 1
    editor.keyboard("assistant-light-apply-id", proposalId=accepted["proposalId"])
    duplicate = native_state(editor, "duplicate-apply")
    assert_native(duplicate, values, 1, 0)
    assert duplicate["lightEdits"]["commits"] == applied["lightEdits"]["commits"]
    editor.keys("Ctrl", "Z")
    undone = native_state(editor, "undone")
    assert_native(undone, {**original_values, KEY_NODE: accepted["before"]}, 0, 1)
    editor.keys("Ctrl", "Y")
    assert_native(native_state(editor, "redone"), values, 1, 0)

    set_proposal(editor, 48)
    editor.keyboard("assistant-light-select", sourceNode=FILL_NODE)
    no_apply(proposal_state(editor))
    other_selected = native_state(editor, "selection-changed")
    assert_native(other_selected, values, 1, 0)
    assert any(row.get("sourceNode") == FILL_NODE and row["selected"] for row in other_selected["lightEdits"]["lights"])
    editor.keyboard("assistant-light-select", sourceNode=KEY_NODE)

    set_proposal(editor, 51)
    editor.keyboard("assistant-light-manual-edit", intensity=39)
    no_apply(proposal_state(editor))
    revised_values = {**values, KEY_NODE: 39.0}
    assert_native(native_state(editor, "revision-changed"), revised_values, 2, 0)

    deleted_preview = displayed_diff(set_proposal(editor, 57))
    editor.keyboard("assistant-light-delete-target", sourceNode=KEY_NODE)
    editor.keyboard("assistant-light-apply-id", proposalId=deleted_preview["proposalId"])
    no_apply(proposal_state(editor))
    assert_native(native_state(editor, "target-deleted"), {FILL_NODE: 9.0}, 3, 0)
    editor.keys("Ctrl", "Z")
    assert_native(native_state(editor, "undo-target-deletion"), revised_values, 2, 1)
    editor.keyboard("assistant-light-apply-id", proposalId=deleted_preview["proposalId"])
    no_apply(proposal_state(editor))
    assert_native(native_state(editor, "restored-target-preview-stale"), revised_values, 2, 1)
    editor.keys("Ctrl", "Y")
    assert_native(native_state(editor, "redo-target-deletion"), {FILL_NODE: 9.0}, 3, 0)
    editor.keyboard("assistant-light-select", sourceNode=FILL_NODE)

    set_proposal(editor, 54)
    editor.keyboard("assistant-light-load", path=str(replacement))
    def replaced():
        state = native_state(editor, "replacement")
        return state if light_values(state) == replacement_values else None

    swapped = editor.wait("replacement light fixture", replaced, timeout=60)
    assert_native(swapped, replacement_values, 0, 0)
    no_apply(proposal_state(editor))
    editor.keyboard("assistant-light-select", sourceNode=KEY_NODE)

    closed_preview = displayed_diff(set_proposal(editor, 88))
    toggle_panel(editor)
    assert "lightProposal" not in editor.keyboard("wait", frames=4)
    editor.keyboard("assistant-light-apply-id", proposalId=closed_preview["proposalId"])
    assert_native(native_state(editor, "panel-closed"), replacement_values, 0, 0)
    toggle_panel(editor)
    open_tab(editor)
    editor.keyboard("assistant-light-apply-id", proposalId=closed_preview["proposalId"])
    no_apply(proposal_state(editor))
    assert_native(native_state(editor, "panel-reopened"), replacement_values, 0, 0)

    return {"build": baseline["build"], "preview": preview, "revisedPreview": revised, "appliedDiff": accepted,
            "previewScreenshot": str(screenshot), "historyStepsForApply": 1, "undoneAndRedone": True,
            "duplicateApplyIgnored": True,
            "selectionChangeDisarmed": True, "manualEditDisarmed": True, "targetDeletionDisarmed": True,
            "targetDeletionUndoRedoPreservedSurvivingLight": True,
            "replacementDisarmed": True, "closeDisarmed": True, "fixtures": [str(original), str(replacement)]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--probe-exe", type=Path)
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="assistant-light-native-", dir=args.output_dir.resolve()))
    print(f"Assistant light proposal evidence {work}", flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    original, replacement = work / "source.gltf", work / "replacement.gltf"
    scene_fixture(original, 18, 9)
    scene_fixture(replacement, 7, 3)
    source_hashes = {path: digest(path) for path in (original, replacement)}
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    options = ["--hidden", "--validation", "--width", "1440", "--height", "1000", "--msaa", "1",
               "--no-taa", "--no-bloom", "--no-ddgi", "--render-technique", "deferred-raster",
               "--display-mode", "lit", "--environment-intensity", "0", "--directional-intensity", "0",
               "--camera-position", "0", "0", "6", "--camera-target", "0", "0", "0", "--model", str(original)]
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        result = verify_editor(editor, original, replacement)
        if args.expected_revision:
            assert result["build"]["revision"] == args.expected_revision, result["build"]
        editor.close()
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    assert {path: digest(path) for path in source_hashes} == source_hashes
    result["sourceSha256"] = {path.name: sha for path, sha in source_hashes.items()}
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("Assistant light proposal native Windows playback passed", flush=True)


if __name__ == "__main__":
    main()

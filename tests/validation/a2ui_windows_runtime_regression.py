"""Verify A2UI playback and real ImGui keyboard interaction on the Windows renderer."""

import argparse
import json
import os
from pathlib import Path
from tempfile import mkdtemp

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja, verify_validation


PANEL = "Assistant Surfaces"
FIXTURE = REPO / "tests/fixtures/a2ui/editor-surfaces.jsonl"

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace a2ui_test {
inline nlohmann::json panel;
inline int frame{};
inline bool advance{};
}
"""

PANEL_STATE = r"""
    a2ui_test::frame = ImGui::GetFrameCount();
    a2ui_test::panel = {{"cursor", state.cursor}, {"active", state.active},
                       {"error", state.fileError.empty() ? state.surfaces.lastError() : state.fileError},
                       {"surfaces", nlohmann::json::object()}, {"docked", ImGui::IsWindowDocked()}};
    for (const auto& [id, surface] : state.surfaces.surfaces()) {
      auto& result = a2ui_test::panel["surfaces"][id];
      result = {{"generation", surface.generation}, {"components", nlohmann::json::object()}};
      for (const auto& [componentId, component] : surface.components) {
        const auto* value = state.surfaces.resolve(surface, component.value);
        result["components"][componentId] =
            {{"value", value ? *value : nlohmann::json(nullptr)}, {"label", component.label}};
      }
    }
"""


def build_probe(build, work):
    ninja = release_ninja(build)
    header = work / "a2ui_observation.h"
    header.write_text(OBSERVATION, encoding="utf-8")
    probe_header = work / "a2ui_keyboard.h"
    probe = replace_once(PROBE_HEADER.read_text(encoding="utf-8"), '#include "windows_keyboard_review_observation.h"',
                         f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{header.as_posix()}"')
    probe = replace_once(probe, '    } else if (action_ == "diagnostics-size") {',
                         '    } else if (action_ == "a2ui-async-step") {\n'
                         '      a2ui_test::advance = true;\n'
                         '    } else if (action_ == "a2ui-panel-focus") {\n'
                         '      ImGui::SetWindowFocus("Assistant Surfaces");\n'
                         '    } else if (action_ == "diagnostics-size") {')
    probe = replace_once(probe, '      result["frame"] = context->FrameCount;',
                         '      if (a2ui_test::frame == context->FrameCount) result["a2ui"] = a2ui_test::panel;\n'
                         '      result["frame"] = context->FrameCount;')
    probe_header.write_text(probe, encoding="utf-8")

    app_path = REPO / "src/app/Application.cpp"
    app = replace_once(app_path.read_text(encoding="utf-8"), '#include <dwmapi.h>',
                       f'#include <dwmapi.h>\n#include "{probe_header.as_posix()}"')
    app = replace_once(app, '  uint64_t captureTick = 0;\n  while (!window_->shouldClose()) {',
                       '  uint64_t captureTick = 0;\n  keyboard_review_test::Playback playback;\n'
                       '  while (!window_->shouldClose()) {')
    app = replace_once(app, '    window_->pollEvents();\n    renderer_->processInput(dt);',
                       '    window_->pollEvents();\n'
                       '    playback.beforeFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    renderer_->processInput(dt);')
    app = replace_once(app, '    renderer_->drawFrame(framebufferResized_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;',
                       '    renderer_->drawFrame(framebufferResized_);\n'
                       '    playback.afterFrame(window_->getNativeWindow(), *renderer_);\n'
                       '    if (renderer_->gfxCaptureComplete()) break;')

    host_path = REPO / "src/utility/GuiManagerA2ui.cpp"
    observation = f'#include "{OBSERVATION_HEADER.as_posix()}"\n#include "{header.as_posix()}"'
    host = replace_once(host_path.read_text(encoding="utf-8"), '#include <imgui_stdlib.h>',
                        '#include <imgui_stdlib.h>\n' + observation)
    host = replace_once(host, 'ImGui::Button("Next message")',
                        'keyboard_review_test::ObserveWidget("Next message", ImGui::Button("Next message"))')
    host = replace_once(host, 'ImGui::Button("Cancel replay")',
                        'keyboard_review_test::ObserveWidget("Cancel replay", ImGui::Button("Cancel replay"))')
    host = replace_once(host, "    const auto& error = state.fileError.empty()",
                        "    if (std::exchange(a2ui_test::advance, false)) state.next();\n"
                        "    const auto& error = state.fileError.empty()")
    host = replace_once(host, "        state.surfaces.setGpuPassSumMs(measured);\n      }\n    });",
                        "        state.surfaces.setGpuPassSumMs(measured);\n      }\n    });\n" + PANEL_STATE)

    panel_path = REPO / "src/utility/A2uiPanel.cpp"
    panel = replace_once(panel_path.read_text(encoding="utf-8"), '#include <imgui_internal.h>',
                         '#include <imgui_internal.h>\n' + observation)
    for label, alias in (('ImGui::BeginCombo("##selection"', "component.label"),
                         ('ImGui::Selectable("##option"', "choice->label"),
                         ('ImGui::Button("##activate"', "component.label")):
        # Observe the submitted widget without changing its ID or dispatch.
        lines = panel.splitlines(keepends=True)
        index, = [index for index, line in enumerate(lines) if label in line]
        line = lines[index]
        start = line.index(label)
        end = line.rfind(";") if label.startswith("ImGui::BeginCombo") else line.rfind(")")
        lines[index] = (line[:start] + f"keyboard_review_test::ObserveWidget({alias}, " +
                        line[start:end] + ")" + line[end:])
        panel = "".join(lines)

    gui_path = REPO / "src/utility/GuiManager.cpp"
    gui = replace_once(gui_path.read_text(encoding="utf-8"), '#include <imgui_stdlib.h>',
                       '#include <imgui_stdlib.h>\n' + observation)
    gui = replace_once(gui, "  ImGui::NewFrame();",
                       "  keyboard_review_test::ApplyReplayMousePosition();\n  ImGui::NewFrame();")
    for expression, label in (
        ('ImGui::BeginCombo("##viewport-camera", orthographic ? "Orthographic" : "Perspective")', "Viewport projection"),
        ('ImGui::Selectable("Orthographic", orthographic)', "Orthographic projection"),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')

    sources = (
        (app_path, app, "src/CMakeFiles/VulkanSceneRenderer_Core.dir/app/Application.cpp.obj"),
        (host_path, host, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManagerA2ui.cpp.obj"),
        (panel_path, panel, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/A2uiPanel.cpp.obj"),
        (gui_path, gui, "src/utility/CMakeFiles/VulkanSceneRenderer_ui.dir/GuiManager.cpp.obj"),
    )
    return link_probe(ninja, build, work, [compile_copy(ninja, build, work, *source) for source in sources])


def panel_snapshot(editor):
    return editor.keyboard("wait", frames=3)


def component(state, name):
    return state["a2ui"]["surfaces"]["timings"]["components"][name]


def verify_interaction(editor, work, revision):
    def opened_panel():
        state = panel_snapshot(editor)
        return state if "a2ui" in state else None

    initial = editor.wait("open the docked replay panel", opened_panel, timeout=12)
    assert initial["a2ui"]["docked"] and initial["a2ui"]["cursor"] == 0, initial
    for _ in range(4):
        editor.press("Next message", PANEL)
    opened = panel_snapshot(editor)
    assert set(opened["a2ui"]["surfaces"]) == {"timings", "review"}, opened
    assert component(opened, "fixtureValue")["value"] == 8.4
    old_generation = opened["a2ui"]["surfaces"]["timings"]["generation"]

    editor.press("Show", PANEL)
    editor.press("Frame timing")
    selected = panel_snapshot(editor)
    assert component(selected, "metric")["value"] == "frame", selected
    editor.press("Refresh GPU timings", PANEL)
    measured = component(panel_snapshot(editor), "hostValue")["value"]
    assert isinstance(measured, (int, float)) and measured > 0, measured

    before = editor.focus("Show", PANEL)
    for _ in range(2):
        editor.keyboard("a2ui-async-step")
    updated = panel_snapshot(editor)
    assert updated["navId"] == before["navId"] and updated["focusedWidget"] == "Show", updated
    assert component(updated, "metric")["value"] == "frame"
    assert component(updated, "fixtureValue") == {"value": 7.6, "label": "Recorded sample (updated)"}
    screenshot = editor.capture("assistant-surfaces.png")

    for _ in range(5):
        editor.keyboard("a2ui-async-step")
    reused = panel_snapshot(editor)
    assert reused["a2ui"]["surfaces"]["timings"]["generation"] != old_generation
    assert component(reused, "root")["value"] == "New timing surface"
    editor.keyboard("a2ui-async-step")
    fallback = panel_snapshot(editor)
    assert "catalog" in fallback["a2ui"]["error"].lower(), fallback
    assert component(fallback, "root")["value"] == "New timing surface"

    first_telemetry = work / "viewport-before.json"
    editor.keyboard("telemetry", path=str(first_telemetry))
    editor.click_widget("Viewport projection")
    editor.click_widget("Orthographic projection")
    last_telemetry = work / "viewport-after.json"
    editor.keyboard("telemetry", path=str(last_telemetry))
    first = json.loads(first_telemetry.read_bytes())
    last = json.loads(last_telemetry.read_bytes())
    if revision:
        assert last["build"]["revision"] == revision, last["build"]
    assert first["camera"]["unjitteredViewProjColumns"] != last["camera"]["unjitteredViewProjColumns"]

    editor.keyboard("a2ui-panel-focus")
    editor.press("Cancel replay", PANEL)
    canceled = panel_snapshot(editor)
    assert not canceled["a2ui"]["active"] and not canceled["a2ui"]["surfaces"], canceled
    return {"build": last["build"], "measuredGpuPassSumMs": measured, "screenshot": str(screenshot),
            "nativeDpi": updated["nativeDpi"], "testInstrumentation": True, "keyboardFocusRetained": True,
            "viewportProjectionChanged": True, "unsupportedCatalog": fallback["a2ui"]["error"]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--probe-exe", type=Path)
    args = parser.parse_args()
    build = args.build_dir.resolve(strict=True)
    args.output_dir.mkdir(parents=True, exist_ok=True)
    work = Path(mkdtemp(prefix="a2ui-native-", dir=args.output_dir.resolve()))
    print(f"A2UI evidence {work}", flush=True)
    probe = args.probe_exe.resolve(strict=True) if args.probe_exe else build_probe(build, work)
    replay = work / "replay.jsonl"
    unsupported = {"version": "1.0", "createSurface": {"surfaceId": "unsupported",
                   "catalogId": "https://invalid.example/catalog"}}
    replay.write_text(FIXTURE.read_text(encoding="utf-8").rstrip() + "\n" + json.dumps(unsupported) + "\n",
                      encoding="utf-8")
    (work / "vk_layer_settings.txt").write_text("khronos_validation.validate_sync = true\n", encoding="ascii")
    env = {**os.environ, "VK_LAYER_SETTINGS_PATH": str(work), "VK_LOADER_DEBUG": "layer",
           "VK_LOADER_LAYERS_DISABLE": "~implicit~"}
    options = ["--hidden", "--validation", "--width", "1440", "--height", "1000", "--msaa", "1",
               "--no-taa", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
               "--model", "models/validation/cornell_box_local_light.gltf", "--a2ui-replay", str(replay)]
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        result = verify_interaction(editor, work, args.expected_revision)
        editor.close()
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("A2UI native Windows playback passed", flush=True)


if __name__ == "__main__":
    main()

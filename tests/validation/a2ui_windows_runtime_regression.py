"""Verify offline A2UI replay, GPU timing and optional local inference in the Windows editor."""

import argparse
import json
import math
import os
from pathlib import Path
from tempfile import mkdtemp

from dataset_capture_jobs_windows_runtime_regression import CaptureEditor
from keyboard_review_windows_runtime_regression import OBSERVATION_HEADER, PROBE_HEADER, compile_copy, replace_once
from review_project_windows_runtime_regression import REPO, link_probe, release_ninja, verify_validation


PANEL = "Assistant Surfaces"
LIVE_TAB = "Live GPU timing"
ASSISTANT_TAB = "Live assistant"
PASS_SELECTOR = "GPU pass"
MEASURE = "Measure GPU pass"
CANCEL = "Cancel measurement"
FIXTURE = REPO / "tests/fixtures/a2ui/editor-surfaces.jsonl"

OBSERVATION = r"""
#pragma once
#include <nlohmann/json.hpp>
namespace a2ui_test {
inline nlohmann::json panel;
inline nlohmann::json live;
inline nlohmann::json assistant;
inline int frame{};
inline int liveFrame{};
inline int assistantFrame{};
inline bool advance{};
}
"""

ASSISTANT_STATE = r"""
    a2ui_test::assistantFrame = ImGui::GetFrameCount();
    const char* status = "idle";
    switch (result.status) {
      case Status::Idle: break;
      case Status::Pending: status = "pending"; break;
      case Status::Complete: status = "complete"; break;
      case Status::Cancelled: status = "cancelled"; break;
      case Status::Failed: status = "failed"; break;
    }
    a2ui_test::assistant = {{"status", status}, {"message", result.message},
                           {"provider", assistantProvider ? providerName(*assistantProvider) : ""},
                           {"model", assistantModel}, {"port", localPort},
                           {"docked", ImGui::IsWindowDocked()}, {"answers", nlohmann::json::object()}};
    if (completedTiming) {
      const auto& input = *completedTiming;
      a2ui_test::assistant["offered"] = {{"pass", input.pass}, {"samples", input.samples},
          {"medianMs", input.medianMs}, {"minMs", input.minMs}, {"maxMs", input.maxMs}};
    }
    for (const auto& [id, surface] : assistantSession.surfaces().surfaces())
      a2ui_test::assistant["answers"][id] = surface.dataModel;
"""

LIVE_STATE = r"""
    a2ui_test::liveFrame = ImGui::GetFrameCount();
    const auto& timingSurface = liveTiming.surfaces().surfaces().at("gpu-pass-timing");
    a2ui_test::live = {{"model", timingSurface.dataModel.at("local")}, {"docked", ImGui::IsWindowDocked()},
                       {"shown", timingSurface.components.at("root").children}};
    if (const auto& timer = timingSurface.components.find("timer");
        timer != timingSurface.components.end()) {
      auto& timers = a2ui_test::live["timers"] = nlohmann::json::array();
      for (const auto& option : timer->second.options) timers.push_back(option.value);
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
                         '      if (a2ui_test::liveFrame == context->FrameCount) result["gpuTiming"] = a2ui_test::live;\n'
                         '      if (a2ui_test::assistantFrame == context->FrameCount) result["assistant"] = a2ui_test::assistant;\n'
                         '      result["frame"] = context->FrameCount;')
    probe = replace_once(probe, '    } else if (action_ == "click") {',
                         '    } else if (action_ == "a2ui-click-sequence") {\n'
                         '      const auto step = frame_ % 3;\n'
                         '      const auto position = command_->at("positions").at(frame_ / 3).get<std::array<int, 2>>();\n'
                         '      const auto location = MAKELPARAM(position[0], position[1]);\n'
                         '      const auto origin = ImGui::GetMainViewport()->Pos;\n'
                         '      replayMousePosition = ImVec2(origin.x + position[0], origin.y + position[1]);\n'
                         '      if (step == 1) SendMessageW(native, WM_LBUTTONDOWN, MK_LBUTTON, location);\n'
                         '      if (step == 2) SendMessageW(native, WM_LBUTTONUP, 0, location);\n'
                         '    } else if (action_ == "click") {')
    probe = replace_once(probe, '    if (action_ == "keys" && frame_ < 2) return;',
                         '    if (action_ == "a2ui-click-sequence" && frame_ < 3 * command_->at("positions").size()) return;\n'
                         '    if (action_ == "keys" && frame_ < 2) return;')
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
    for expression, label in (
        ('ImGui::BeginTabItem("Live GPU timing")', LIVE_TAB),
        ('ImGui::BeginTabItem("Live assistant")', ASSISTANT_TAB),
        ('ImGui::Button("Cancel measurement")', CANCEL),
        ('ImGui::BeginCombo("##AssistantProvider", providerPreview)', "Assistant provider"),
        ('ImGui::InputTextWithHint("##AssistantModel", "Configured model ID", &assistantModel)', "Assistant model"),
        ('ImGui::InputInt("##AssistantLocalPort", &localPort, 0)', "Assistant local port"),
        ('ImGui::Button(send)', "Send assistant request"),
    ):
        host = replace_once(host, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
    selection = 'ImGui::Selectable(providerName(option), selected)'
    host = replace_once(host, selection, f'keyboard_review_test::ObserveNativeWidget(providerName(option), {selection})')
    host = replace_once(host, '    liveTiming.syncSelection();', '    liveTiming.syncSelection();\n' + LIVE_STATE)
    assistant_result = '    const auto& result = assistantSession.result();'
    host = replace_once(host, assistant_result, assistant_result + '\n' + ASSISTANT_STATE)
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
        lines[index] = (line[:start] + f"keyboard_review_test::ObserveNativeWidget({alias}, " +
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
        ('ImGui::BeginMenu("Render")', "Render menu"),
    ):
        gui = replace_once(gui, expression, f'keyboard_review_test::ObserveNativeWidget("{label}", {expression})')
    technique_menu = 'ImGui::MenuItem(option.label.c_str(), nullptr, selected, option.available)'
    gui = replace_once(gui, technique_menu,
                       f'keyboard_review_test::ObserveNativeWidget(option.label, {technique_menu})')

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
    assert component(updated, "fixtureValue") == {"value": 7.6, "label": "Synthetic recorded sample (updated)"}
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


def verify_live_timing(editor):
    def await_timing(label, accept, timeout=15):
        def result():
            state = panel_snapshot(editor)
            live = state.get("gpuTiming")
            return state if live and accept(live) else None
        return editor.wait(label, result, timeout=timeout)

    editor.keyboard("a2ui-panel-focus")
    editor.click_widget(LIVE_TAB)
    ready = await_timing("live GPU timer list", lambda live: live["model"]["status"] == "ready")
    live = ready["gpuTiming"]
    assert live["docked"] and len(live["timers"]) >= 2, live
    timer = next(name for name in live["timers"] if name != live["model"]["timer"])
    editor.press(PASS_SELECTOR, PANEL)
    editor.press(timer)
    chosen = await_timing("selected GPU pass", lambda live: live["model"]["timer"] == timer)
    initial_context = chosen["gpuTiming"]["model"]["context"]
    assert initial_context["technique"] == "deferred-raster" and initial_context["msaa"] == 1, initial_context
    assert initial_context["model"].lower().endswith("cornell_box_local_light.gltf"), initial_context
    assert initial_context["width"] > 0 and initial_context["height"] > 0, initial_context

    editor.press(MEASURE, PANEL)
    before_cancel = await_timing("running GPU measurement", lambda live: live["model"]["status"] == "running")
    assert before_cancel["gpuTiming"]["model"]["measuredPass"] == timer, before_cancel
    assert before_cancel["gpuTiming"]["model"]["medianMs"] is None, before_cancel
    cancel_position = before_cancel["nativeWidgets"][CANCEL]
    editor.keyboard("click", position=[round(value) for value in cancel_position])
    cancelled = await_timing("operator cancellation", lambda live: live["model"]["status"] == "cancelled")
    assert cancelled["gpuTiming"]["model"]["medianMs"] is None, cancelled

    editor.press(MEASURE, PANEL)
    complete = await_timing("completed GPU statistics", lambda live: live["model"]["status"] == "complete")
    stats = complete["gpuTiming"]["model"]
    assert stats["timer"] == stats["measuredPass"] == timer and stats["source"] not in ("", "none"), stats
    assert stats["context"] == initial_context and stats["sampleCount"] == stats["requestedSamples"] == 30, stats
    limits = [stats[key] for key in ("minMs", "medianMs", "maxMs")]
    assert all(isinstance(value, (int, float)) and math.isfinite(value) for value in limits), stats
    assert 0 <= limits[0] <= limits[1] <= limits[2] and limits[2] > 0, stats
    assert "timingStats" in complete["gpuTiming"]["shown"], complete
    screenshot = editor.capture("assistant-surfaces-live-gpu-timing.png")

    # Locate the actual menu item. Then activate measurement, open the menu
    # and select Forward over consecutive frames before the session completes.
    editor.click_widget("Render menu")
    menu = panel_snapshot(editor)
    forward_item = "Forward rendering"
    forward_position = menu["nativeWidgets"][forward_item]
    editor.keys("Escape")
    positions = [complete["nativeWidgets"][MEASURE], complete["nativeWidgets"]["Render menu"], forward_position]
    editor.keyboard("a2ui-click-sequence", positions=[[round(value) for value in xy] for xy in positions])
    interrupted = await_timing("render technique cancellation", lambda live: live["model"]["status"] == "cancelled")
    interrupted = interrupted["gpuTiming"]["model"]
    assert "context" in interrupted["reason"].lower(), interrupted
    assert all(interrupted[key] is None for key in ("minMs", "medianMs", "maxMs")), interrupted
    assert interrupted["context"] == initial_context, interrupted
    forward_telemetry = editor.work / "forward-after-invalidation.json"
    editor.keyboard("telemetry", path=str(forward_telemetry))
    assert json.loads(forward_telemetry.read_bytes())["technique"] == "forward-raster"
    return {"selectedPass": timer, "measurement": stats, "contextChangeCancellation": interrupted,
            "userCancellation": cancelled["gpuTiming"]["model"], "screenshot": str(screenshot)}


def verify_live_assistant(editor, measurement, port, model):
    expected = {"pass": measurement["measuredPass"], "samples": measurement["sampleCount"],
                **{key: measurement[key] for key in ("medianMs", "minMs", "maxMs")}}
    editor.keyboard("a2ui-panel-focus")
    editor.click_widget(ASSISTANT_TAB)
    opened = panel_snapshot(editor)["assistant"]
    assert opened["docked"] and opened["status"] == "idle" and opened["provider"] == "", opened
    assert opened["offered"] == expected, opened
    editor.press("Assistant provider", PANEL)
    editor.press("Local llama.cpp")
    editor.enter("Assistant model", model, PANEL)
    editor.enter("Assistant local port", port, PANEL)
    ready = panel_snapshot(editor)["assistant"]
    assert ready["status"] == "idle" and not ready["answers"], ready
    assert (ready["provider"], ready["model"], ready["port"]) == ("Local llama.cpp", model, port), ready
    assert ready["offered"] == expected, ready
    editor.press("Send assistant request", PANEL)

    def finished():
        state = panel_snapshot(editor).get("assistant")
        return state if state and state["status"] in {"complete", "failed", "cancelled"} else None

    answered = editor.wait("local inference response", finished, timeout=70)
    assert answered["status"] == "complete", answered
    assert len(answered["answers"]) == 1, answered
    answer, = answered["answers"].values()
    assert answer == {**expected, "summary": answered["message"]} and answer["summary"].strip(), answered
    screenshot = editor.capture("assistant-surfaces-local-inference.png")
    return {"provider": ready["provider"], "model": model, "port": port, "offered": expected,
            "answer": answer, "screenshot": str(screenshot)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    parser.add_argument("--expected-revision")
    parser.add_argument("--probe-exe", type=Path)
    parser.add_argument("--assistant-local-port", type=int, help="Test live inference against this llama.cpp loopback port")
    parser.add_argument("--assistant-local-model", default="renderer-fixture")
    args = parser.parse_args()
    if args.assistant_local_port is not None and not 1 <= args.assistant_local_port <= 65535:
        parser.error("--assistant-local-port must be between 1 and 65535")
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
    env.pop("CONTAINER_GEMINI_API_KEY", None)
    options = ["--hidden", "--validation", "--width", "1440", "--height", "1000", "--msaa", "1",
               "--no-taa", "--no-ddgi", "--no-ray-query", "--no-native-ray-cache",
               "--render-technique", "deferred-raster",
               "--model", "models/validation/cornell_box_local_light.gltf", "--a2ui-replay", str(replay)]
    editor = CaptureEditor(probe, work / "editor", env, options)
    try:
        result = verify_interaction(editor, work, args.expected_revision)
        result["liveGpuTiming"] = verify_live_timing(editor)
        if args.assistant_local_port is not None:
            result["liveAssistant"] = verify_live_assistant(editor, result["liveGpuTiming"]["measurement"],
                                                           args.assistant_local_port, args.assistant_local_model)
        editor.close()
        verify_validation(editor.log)
    finally:
        if editor.process.poll() is None:
            editor.process.kill()
            editor.process.wait(30)
    (work / "results.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("A2UI native Windows playback and live GPU timing passed", flush=True)
    if args.assistant_local_port is not None:
        print("A2UI native local inference passed", flush=True)


if __name__ == "__main__":
    main()

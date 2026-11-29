#include "Container/renderer/debug/DebugUiPresenter.h"

#include "Container/renderer/core/RenderGraph.h"
#include "Container/utility/GuiManager.h"

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace container::renderer {

namespace {

using container::ui::GuiRenderPassState;
using container::ui::RenderPassToggle;

RenderPassId renderPassToggleId(const RenderPassToggle& toggle) {
  if (toggle.passId && *toggle.passId < kRenderPassIdCount) {
    return static_cast<RenderPassId>(*toggle.passId);
  }
  return renderPassIdFromName(toggle.name);
}

const RenderPassToggle* findRenderPassToggle(
    std::span<const RenderPassToggle> toggles,
    RenderPassId id) {
  const auto toggle = std::ranges::find_if(toggles, [id](const auto& row) {
    return renderPassToggleId(row) == id;
  });
  return toggle != toggles.end() ? &*toggle : nullptr;
}

const RenderPassExecutionStatus* findExecutionStatus(
    std::span<const RenderPassExecutionStatus> statuses, RenderPassId id) {
  const auto status = std::ranges::find(statuses, id, &RenderPassExecutionStatus::id);
  return status != statuses.end() ? &*status : nullptr;
}

std::string executionNoteForPass(const RenderPassExecutionStatus& status) {
  switch (status.skipReason) {
    case RenderPassSkipReason::None:
      return {};
    case RenderPassSkipReason::Disabled:
      return "Disabled in the render graph.";
    case RenderPassSkipReason::MissingPassDependency:
      return status.blockingPass == RenderPassId::Invalid
          ? "A required pass is unavailable."
          : "Requires " + std::string(renderPassName(status.blockingPass)) + ".";
    case RenderPassSkipReason::MissingResource:
      return status.blockingResource == RenderResourceId::Invalid
          ? "A required render resource is unavailable."
          : "Missing " + std::string(renderResourceName(status.blockingResource)) + ".";
    case RenderPassSkipReason::MissingRecordCallback:
      return "The render technique has no recorder for this pass.";
    case RenderPassSkipReason::NotNeeded:
      return "The prepared frame has no work for this pass.";
  }
  return {};
}

std::string techniqueDebugControlKindName(TechniqueDebugControlKind kind) {
  switch (kind) {
  case TechniqueDebugControlKind::Toggle:
    return "toggle";
  case TechniqueDebugControlKind::Integer:
    return "integer";
  case TechniqueDebugControlKind::Float:
    return "float";
  case TechniqueDebugControlKind::Enum:
    return "enum";
  case TechniqueDebugControlKind::Action:
    return "action";
  }
  return {};
}

// The requested checkbox state stays in the UI. The graph's enable flags
// still enforce the full dependency chain for callers that consume them.
using PassEnablement = std::array<std::optional<bool>, kRenderPassIdCount>;

void enforceRenderPassDependencies(const RenderGraph& graph,
                                   PassEnablement& effective) {
  bool changed;
  do {
    changed = false;
    for (const auto& pass : graph.passes()) {
      auto& enabled = effective[static_cast<size_t>(pass.id)];
      if (enabled != true || isProtectedRenderPass(pass.id)) continue;
      if (std::ranges::any_of(renderPassDependencies(pass.id),
          [&effective](RenderPassId dependency) {
            return effective[static_cast<size_t>(dependency)] == false;
          })) {
        enabled = false;
        changed = true;
      }
    }
  } while (changed);
}

RenderGraphDebugModel renderGraphDebugModel(
    const RenderGraph& graph, std::span<const RenderPassToggle> currentRequests) {
  RenderGraphDebugModel debugModel = graph.debugModel();
  const bool prepared = graph.hasCurrentPreparedFrame();
  const auto statuses = prepared ? graph.lastFrameExecutionStatuses()
                                 : graph.executionStatuses();
  for (auto& pass : debugModel.passes) {
    const RenderPassId id = renderPassIdFromName(pass.passName);
    pass.locked = isProtectedRenderPass(id);
    pass.active = false;
    const bool graphEnabled = pass.enabled;
    const auto* request = findRenderPassToggle(currentRequests, id);
    pass.enabled = pass.locked || (request ? request->enabled : graphEnabled);

    if (!pass.enabled) {
      pass.skipReason = renderPassSkipReasonName(RenderPassSkipReason::Disabled);
      pass.dependencyNote = request ? "Disabled in the editor."
                                    : "Disabled by the render technique.";
    } else if (!graphEnabled) {
      const auto dependencies = renderPassDependencies(id);
      const auto disabled = std::ranges::find_if(dependencies, [&graph](RenderPassId dependency) {
        const auto* producer = graph.findPass(dependency);
        return producer && !producer->enabled;
      });
      if (disabled != dependencies.end()) {
        pass.skipReason = renderPassSkipReasonName(RenderPassSkipReason::MissingPassDependency);
        pass.dependencyNote = executionNoteForPass({.skipReason = RenderPassSkipReason::MissingPassDependency,
                                                     .blockingPass = *disabled});
      } else {
        pass.skipReason = "pending";
        pass.dependencyNote = "Waiting for the current toggle to reach the render graph.";
      }
    } else if (const auto* status = findExecutionStatus(statuses, id);
               status && (prepared || !status->active)) {
      pass.active = status->active;
      pass.skipReason = renderPassSkipReasonName(status->skipReason);
      pass.dependencyNote = executionNoteForPass(*status);
    } else {
      pass.skipReason = "pending";
      pass.dependencyNote = "Waiting for a frame prepared with the current graph.";
    }
  }
  return debugModel;
}

GuiRenderPassState renderPassState(const RenderGraphPassDebugState& pass) {
  if (pass.active) return GuiRenderPassState::Active;
  if (pass.skipReason == renderPassSkipReasonName(RenderPassSkipReason::NotNeeded)) {
    return GuiRenderPassState::NotNeeded;
  }
  if (pass.autoDisabled ||
      pass.skipReason == renderPassSkipReasonName(RenderPassSkipReason::MissingPassDependency) ||
      pass.skipReason == renderPassSkipReasonName(RenderPassSkipReason::MissingResource) ||
      pass.skipReason == renderPassSkipReasonName(RenderPassSkipReason::MissingRecordCallback)) {
    return GuiRenderPassState::Blocked;
  }
  if (!pass.enabled || pass.skipReason == renderPassSkipReasonName(RenderPassSkipReason::Disabled)) {
    return GuiRenderPassState::Disabled;
  }
  return GuiRenderPassState::Pending;
}

}  // namespace

void DebugUiPresenter::publishRenderGraphDebugModel(
    container::ui::GuiManager& guiManager,
    const RenderGraphDebugModel& debugModel) {
  std::vector<container::ui::RenderPassToggle> passList;
  passList.reserve(debugModel.passes.size());
  for (const auto& pass : debugModel.passes) {
    const RenderPassId id = renderPassIdFromName(pass.passName);
    container::ui::RenderPassToggle toggle{};
    toggle.name = pass.passName;
    toggle.enabled = pass.enabled;
    toggle.locked = pass.locked || isProtectedRenderPass(id);
    if (id != RenderPassId::Invalid) toggle.passId = static_cast<uint32_t>(id);
    toggle.state = renderPassState(pass);
    toggle.autoDisabled = toggle.state == GuiRenderPassState::Blocked;
    toggle.dependencyNote = pass.dependencyNote;
    if (toggle.locked) {
      if (!toggle.dependencyNote.empty()) toggle.dependencyNote += ' ';
      toggle.dependencyNote += "This pass is protected by the renderer.";
    }
    passList.push_back(std::move(toggle));
  }
  guiManager.setRenderPassList(passList);
}

void DebugUiPresenter::publishTechniqueDebugModel(
    container::ui::GuiManager& guiManager,
    const TechniqueDebugModel& debugModel) {
  container::ui::GuiRenderTechniqueDebugState state{};
  state.techniqueName = debugModel.techniqueName;
  state.displayName = debugModel.displayName;
  state.displayModes.reserve(debugModel.displayModes.size());
  for (const TechniqueDisplayModeOption& mode : debugModel.displayModes) {
    state.displayModes.push_back(
        {.id = mode.id, .label = mode.label, .value = mode.value});
  }

  state.panels.reserve(debugModel.panels.size());
  for (const TechniqueDebugPanel& panel : debugModel.panels) {
    container::ui::GuiRenderTechniqueDebugPanel uiPanel{};
    uiPanel.id = panel.id;
    uiPanel.title = panel.title;
    uiPanel.controls.reserve(panel.controls.size());
    for (const TechniqueDebugControl& control : panel.controls) {
      uiPanel.controls.push_back(
          {.id = control.id,
           .label = control.label,
           .kind = techniqueDebugControlKindName(control.kind)});
    }
    state.panels.push_back(std::move(uiPanel));
  }

  guiManager.setRenderTechniqueDebugState(std::move(state));
}

void DebugUiPresenter::publishRenderPasses(
    container::ui::GuiManager& guiManager,
    const RenderGraph& graph) {
  publishRenderGraphDebugModel(guiManager,
      renderGraphDebugModel(graph, guiManager.renderPassToggles()));
}

bool DebugUiPresenter::applyRenderPassToggles(
    container::ui::GuiManager& guiManager,
    RenderGraph& graph) {
  auto& toggles = guiManager.renderPassToggles();
  PassEnablement effective{};
  for (const auto& pass : graph.passes())
    effective[static_cast<size_t>(pass.id)] = pass.enabled;
  bool correctedDependencies = false;
  for (auto& toggle : toggles) {
    const RenderPassId id = renderPassToggleId(toggle);
    if (id == RenderPassId::Invalid || !effective[static_cast<size_t>(id)].has_value()) continue;
    if (isProtectedRenderPass(id) && !toggle.enabled) {
      toggle.enabled = true;
      correctedDependencies = true;
    }
    effective[static_cast<size_t>(id)] = toggle.enabled;
  }
  enforceRenderPassDependencies(graph, effective);

  bool appliedChanges = false;
  for (const auto& pass : graph.passes()) {
    const bool enabled = *effective[static_cast<size_t>(pass.id)];
    if (pass.enabled == enabled) continue;
    const auto* toggle = findRenderPassToggle(toggles, pass.id);
    correctedDependencies |= toggle && toggle->enabled != enabled;
    graph.setPassEnabled(pass.id, enabled);
    appliedChanges = true;
  }
  if (appliedChanges || correctedDependencies) {
    publishRenderPasses(guiManager, graph);
  }

  return correctedDependencies;
}

}  // namespace container::renderer

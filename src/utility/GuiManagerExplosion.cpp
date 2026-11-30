#include "Container/utility/GuiManager.h"

#include <glm/geometric.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace container::ui {
namespace {

constexpr char kExplosionWindow[] = "Exploded assembly";
constexpr char kExplosionConfirmation[] = "Saved exploded view###ExplosionViewConfirmation";

const ExplodedAssemblyRuleUi *ExplosionRule(const ExplodedAssemblyUiState &state, uint32_t id) {
  const auto rule = std::ranges::find(state.rules, id, &ExplodedAssemblyRuleUi::id);
  return rule == state.rules.end() ? nullptr : &*rule;
}

std::optional<glm::dvec3> ExplosionDirection(glm::dvec3 direction) {
  if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z))
    return std::nullopt;
  const double scale = std::max({std::abs(direction.x), std::abs(direction.y), std::abs(direction.z)});
  if (scale == 0.0)
    return std::nullopt;
  return glm::normalize(direction / scale);
}

void ExplosionSameLineIfFits(const char *nextLabel) {
  const auto &style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(nextLabel).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
    ImGui::SameLine();
}

}  // namespace

void GuiManager::setExplodedAssemblyUiState(ExplodedAssemblyUiState state) {
  if (explodedAssemblyUiState_.documentGeneration != state.documentGeneration) {
    explodedAssemblyRequest_.reset();
    explodedAssemblyRuleDraft_.reset();
    explodedAssemblyConfirmation_.reset();
    explodedAssemblyViewName_.clear();
    if (const auto *context = ImGui::GetCurrentContext(); context && context->ActiveIdWindow &&
        context->ActiveIdWindow == ImGui::FindWindowByName(kExplosionWindow))
      ImGui::ClearActiveID();
  }
  if (!std::ranges::contains(state.viewNames, explodedAssemblyViewChoice_))
    explodedAssemblyViewChoice_.clear();

  const uint32_t currentId = explodedAssemblyRuleDraft_ ? explodedAssemblyRuleDraft_->id : 0;
  const auto *chosen = ExplosionRule(state, state.focusRuleId.value_or(currentId));
  if (!chosen && !state.rules.empty())
    chosen = &state.rules.front();
  if (chosen) {
    const auto *previous = ExplosionRule(explodedAssemblyUiState_, currentId);
    if (!explodedAssemblyRuleDraft_ || chosen->id != currentId || !previous || chosen->worldDirection != previous->worldDirection ||
        chosen->distance != previous->distance)
      explodedAssemblyRuleDraft_ = *chosen;
  } else {
    explodedAssemblyRuleDraft_.reset();
  }
  explodedAssemblyUiState_ = std::move(state);
}

void GuiManager::queueExplodedAssemblyRequest(ExplodedAssemblyRequest request) {
  request.documentGeneration = explodedAssemblyUiState_.documentGeneration;
  explodedAssemblyRequest_ = std::move(request);
}

void GuiManager::openExplodedAssembly() {
  explodedAssemblyVisible_ = true;
  explodedAssemblyFocus_ = true;
}

void GuiManager::drawExplodedAssemblyRules() {
  using Command = ExplodedAssemblyCommand;
  const auto &state = explodedAssemblyUiState_;
  ImGui::SeparatorText("Part offsets");
  if (!state.selectionLabel.empty())
    ImGui::TextWrapped("Selected  %s", state.selectionLabel.c_str());
  if (!state.canAddSelection && !state.selectionDiagnostic.empty())
    ImGui::TextWrapped("%s", state.selectionDiagnostic.c_str());
  ImGui::BeginDisabled(!state.canAddSelection || explodedAssemblyRequest_.has_value());
  if (ImGui::Button("Add selected"))
    queueExplodedAssemblyRequest({.command = Command::AddSelection});
  ImGui::EndDisabled();
  if (!explodedAssemblyRuleDraft_)
    return;

  ImGui::TextWrapped("A branch moves its descendants. Nested offsets add together.");
  auto &draft = *explodedAssemblyRuleDraft_;
  const auto *rule = ExplosionRule(state, draft.id);
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##ExplosionRule", rule ? rule->occurrenceLabel.c_str() : "Choose an occurrence")) {
    for (const auto &option : state.rules) {
      ImGui::PushID(static_cast<int>(option.id));
      const bool selected = draft.id == option.id;
      const std::string label = option.occurrenceLabel + "###ExplosionRule";
      if (ImGui::Selectable(label.c_str(), selected)) {
        draft = option;
        rule = &option;
      }
      if (selected)
        ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  if (!rule)
    return;
  ImGui::TextUnformatted("World direction X / Y / Z");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputScalarN("##ExplosionDirection", ImGuiDataType_Double, glm::value_ptr(draft.worldDirection),
                      3, nullptr, nullptr, "%.8g");
  ImGui::TextUnformatted("Distance (renderer units)");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputDouble("##ExplosionDistance", &draft.distance, 0.0, 0.0, "%.8g");

  const auto direction = ExplosionDirection(draft.worldDirection);
  const bool valid = direction && std::isfinite(draft.distance) && draft.distance >= 0.0;
  if (!valid)
    ImGui::TextWrapped("Enter a finite, nonzero direction and a finite distance of zero or more.");
  const bool changed = draft.worldDirection != rule->worldDirection || draft.distance != rule->distance;
  ImGui::BeginDisabled(!valid || !changed || explodedAssemblyRequest_.has_value());
  if (ImGui::Button("Apply offset")) {
    draft.worldDirection = *direction;
    queueExplodedAssemblyRequest({.command = Command::UpdateRule, .ruleId = rule->id,
                                 .worldDirection = draft.worldDirection, .distance = draft.distance});
  }
  ImGui::EndDisabled();
  ExplosionSameLineIfFits("Remove rule");
  ImGui::BeginDisabled(explodedAssemblyRequest_.has_value());
  if (ImGui::Button("Remove rule"))
    queueExplodedAssemblyRequest({.command = Command::RemoveRule, .ruleId = rule->id});
  ImGui::EndDisabled();
}

void GuiManager::drawExplodedAssemblyViews() {
  using Command = ExplodedAssemblyCommand;
  const auto &state = explodedAssemblyUiState_;
  ImGui::SeparatorText("Saved views");
  ImGui::BeginDisabled(state.viewNames.empty());
  ImGui::SetNextItemWidth(-FLT_MIN);
  const char *preview = explodedAssemblyViewChoice_.empty()
      ? (state.viewNames.empty() ? "No saved views" : "Choose a saved view") : explodedAssemblyViewChoice_.c_str();
  if (ImGui::BeginCombo("##ExplosionSavedView", preview)) {
    for (size_t index = 0; index < state.viewNames.size(); ++index) {
      const auto &name = state.viewNames[index];
      ImGui::PushID(static_cast<int>(index));
      const bool selected = explodedAssemblyViewChoice_ == name;
      if (ImGui::Selectable((name + "###ExplosionView").c_str(), selected)) {
        explodedAssemblyViewChoice_ = name;
        explodedAssemblyViewName_ = name;
      }
      if (selected)
        ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::EndDisabled();

  ImGui::BeginDisabled(explodedAssemblyViewChoice_.empty() || explodedAssemblyRequest_.has_value());
  if (ImGui::Button("Load view"))
    queueExplodedAssemblyRequest({.command = Command::LoadView, .viewName = explodedAssemblyViewChoice_});
  ExplosionSameLineIfFits("Delete view…");
  if (ImGui::Button("Delete view…")) {
    explodedAssemblyConfirmation_ = ExplodedAssemblyRequest{.command = Command::DeleteView,
        .viewName = explodedAssemblyViewChoice_};
    ImGui::OpenPopup(kExplosionConfirmation);
  }
  ImGui::EndDisabled();

  ImGui::TextUnformatted("View name");
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputText("##ExplosionViewName", &explodedAssemblyViewName_);
  const auto &name = explodedAssemblyViewName_;
  const bool validName = !name.empty() && name.size() <= 512 &&
      std::ranges::none_of(name, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
  ImGui::BeginDisabled(!validName || explodedAssemblyRequest_.has_value());
  if (ImGui::Button("Save view")) {
    ExplodedAssemblyRequest request{.command = Command::SaveView, .viewName = name};
    if (std::ranges::contains(state.viewNames, name)) {
      request.replaceExisting = true;
      explodedAssemblyConfirmation_ = std::move(request);
      ImGui::OpenPopup(kExplosionConfirmation);
    } else {
      explodedAssemblyViewChoice_ = name;
      queueExplodedAssemblyRequest(std::move(request));
    }
  }
  ImGui::EndDisabled();
  if (!validName && !name.empty())
    ImGui::TextWrapped("Use a name of up to 512 UTF-8 bytes without control characters.");

  const float width = std::min(340.0f * ImGui::GetStyle().FontScaleDpi, ImGui::GetMainViewport()->WorkSize.x * 0.9f);
  ImGui::SetNextWindowSize({width, 0.0f}, ImGuiCond_Appearing);
  if (ImGui::BeginPopupModal(kExplosionConfirmation, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (!explodedAssemblyConfirmation_) {
      ImGui::CloseCurrentPopup();
    } else {
      const auto &request = *explodedAssemblyConfirmation_;
      const bool replacing = request.command == Command::SaveView;
      ImGui::TextWrapped(replacing ? "Replace the saved view %s with the current offsets?" : "Delete the saved view %s?",
                         request.viewName.c_str());
      ImGui::BeginDisabled(state.busy || explodedAssemblyRequest_.has_value());
      const bool confirmed = ImGui::Button(replacing ? "Replace view" : "Delete view");
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (ImGui::Button("Cancel") || confirmed || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (confirmed) {
          if (replacing)
            explodedAssemblyViewChoice_ = request.viewName;
          queueExplodedAssemblyRequest(request);
        }
        explodedAssemblyConfirmation_.reset();
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::EndPopup();
  }
}

void GuiManager::drawExplodedAssembly(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !explodedAssemblyVisible_)
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  ImGuiID dockId{};
  if (const auto *sceneControls = ImGui::FindWindowByName("Scene Controls"))
    dockId = sceneControls->DockId;
  else if (const auto *settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls")))
    dockId = settings->DockId;
  if (dockId) {
    ImGui::SetNextWindowDockID(dockId, ImGuiCond_FirstUseEver);
  } else {
    const auto offset = glm::vec2(16.0f * dpi);
    const auto size = glm::min(glm::vec2(410.0f, 660.0f) * dpi, glm::max(workArea.size - 2.0f * offset, glm::vec2(1.0f)));
    ImGui::SetNextWindowPos({workArea.position.x + offset.x, workArea.position.y + offset.y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({size.x, size.y}, ImGuiCond_FirstUseEver);
  }
  if (std::exchange(explodedAssemblyFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (ImGui::Begin(kExplosionWindow, &explodedAssemblyVisible_)) {
    using Command = ExplodedAssemblyCommand;
    const auto &state = explodedAssemblyUiState_;
    if (state.isExploded) {
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.77f, 0.43f, 1.0f));
      ImGui::TextWrapped("%s", kExplosionMeasurementNote);
      ImGui::PopStyleColor();
    }
    if (!state.diagnostic.empty()) {
      if (state.diagnosticIsError)
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.60f, 0.54f, 1.0f));
      ImGui::TextWrapped("%s", state.diagnostic.c_str());
      if (state.diagnosticIsError)
        ImGui::PopStyleColor();
    }

    ImGui::BeginDisabled(state.busy);
    ImGui::TextUnformatted("Explosion factor");
    ImGui::SetNextItemWidth(-FLT_MIN);
    constexpr double minimum = 0.0, maximum = 1.0;
    double factor = state.factor;
    if (ImGui::SliderScalar("##ExplosionFactor", ImGuiDataType_Double, &factor, &minimum, &maximum,
                            "%.2f", ImGuiSliderFlags_AlwaysClamp))
      queueExplodedAssemblyRequest({.command = Command::SetFactor, .factor = factor});
    ImGui::BeginDisabled(factor == 0.0 || explodedAssemblyRequest_.has_value());
    if (ImGui::Button("Reset to zero"))
      queueExplodedAssemblyRequest({.command = Command::SetFactor});
    ImGui::EndDisabled();

    drawExplodedAssemblyRules();
    drawExplodedAssemblyViews();
    ImGui::EndDisabled();
  }
  ImGui::End();
}

}  // namespace container::ui

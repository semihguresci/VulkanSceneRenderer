#include "Container/utility/GuiManager.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <string_view>
#include <utility>

namespace container::ui {
namespace {

void PlaceOnSameLineIfItFits(const char *label, float extra = 0.0f) {
  const auto &style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x + extra;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
    ImGui::SameLine();
}

bool SameLens(const robotics::SensorCameraSettings &a, const robotics::SensorCameraSettings &b) {
  return a.width == b.width && a.height == b.height && a.fx == b.fx && a.fy == b.fy &&
      a.cx == b.cx && a.cy == b.cy && a.nearMeters == b.nearMeters && a.farMeters == b.farMeters;
}

void DrawCalibrationFields(robotics::SensorCameraSettings &calibration) {
  const bool wide = ImGui::GetContentRegionAvail().x >= 265.0f * ImGui::GetStyle().FontScaleDpi;
  if (!ImGui::BeginTable("##PlacementCalibrationFields", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame))
    return;

  const auto draw = [](const char *label, ImGuiDataType type, void *value, const char *format) {
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(label);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputScalar("##Value", type, value, nullptr, nullptr, format);
    ImGui::PopID();
  };
  draw("Image width (px)", ImGuiDataType_U32, &calibration.width, "%u");
  draw("Image height (px)", ImGuiDataType_U32, &calibration.height, "%u");
  draw("Focal length X (px)", ImGuiDataType_Double, &calibration.fx, "%.8g");
  draw("Focal length Y (px)", ImGuiDataType_Double, &calibration.fy, "%.8g");
  draw("Principal point X (px)", ImGuiDataType_Double, &calibration.cx, "%.8g");
  draw("Principal point Y (px)", ImGuiDataType_Double, &calibration.cy, "%.8g");
  draw("Near range (m)", ImGuiDataType_Double, &calibration.nearMeters, "%.8g");
  draw("Far range (m)", ImGuiDataType_Double, &calibration.farMeters, "%.8g");
  ImGui::EndTable();
}

bool MatchesTarget(const CameraPlacementUiTarget &target, std::string_view query) {
  if (query.empty())
    return true;
  const std::string_view name = target.name;
  return std::ranges::search(name, query, [](unsigned char a, unsigned char b) {
    return std::tolower(a) == std::tolower(b);
  }).begin() != name.end() || std::to_string(target.instanceId).find(query) != std::string::npos;
}

void DrawTargetResults(const CameraPlacementUiState &state, const CameraPlacementUiTarget &target,
                       bool first) {
  ImGui::PushID(static_cast<int>(target.instanceId));
  const bool open = ImGui::TreeNodeEx("##PlacementTargetResults", first ? ImGuiTreeNodeFlags_DefaultOpen : 0,
                                    "%s  |  %u", target.name.c_str(), target.instanceId);
  if (open) {
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_BordersInnerH;
    if (ImGui::BeginTable("##PlacementComparison", 3, flags)) {
      ImGui::TableSetupColumn("Camera", ImGuiTableColumnFlags_WidthStretch, 1.14f);
      ImGui::TableSetupColumn("Pixels", ImGuiTableColumnFlags_WidthFixed);
      ImGui::TableSetupColumn("Visibility", ImGuiTableColumnFlags_WidthStretch, 1.0f);
      ImGui::TableHeadersRow();
      for (const auto &candidate : state.candidates) {
        const auto result = std::ranges::find(candidate.results, target.instanceId, &CameraPlacementUiResult::instanceId);
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", candidate.name.c_str());
        ImGui::TableNextColumn();
        if (result == candidate.results.end()) {
          ImGui::TextDisabled("—");
          ImGui::TableNextColumn();
          ImGui::TextWrapped("%s", state.busy ? "Pending" : "Awaiting evaluation");
          continue;
        }
        ImGui::Text("%llu", static_cast<unsigned long long>(result->visiblePixels));
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", result->status.c_str());
        if (!result->detail.empty()) {
          ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
          ImGui::TextWrapped("%s", result->detail.c_str());
          ImGui::PopStyleColor();
        }
      }
      ImGui::EndTable();
    }
    ImGui::TreePop();
  }
  ImGui::PopID();
}

}  // namespace

std::optional<CameraPlacementUiAction> GuiManager::drawCameraPlacementWindow(
    const GuiPanelBounds &workArea, const CameraPlacementUiState &state) {
  if (!initialized_ || !imguiFrameOpen_ || !cameraPlacementVisible_)
    return std::nullopt;

  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto *controls = ImGui::FindWindowByName("Scene Controls");
  const auto *settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID dock = controls ? controls->DockId : settings ? settings->DockId : 0;
  if (dock && ImGui::DockBuilderGetNode(dock))
    ImGui::SetNextWindowDockID(dock, ImGuiCond_FirstUseEver);
  const glm::vec2 offset(16.0f * dpi);
  const auto size = glm::min(glm::vec2(450.0f, 660.0f) * dpi, glm::max(workArea.size - 2.0f * offset, glm::vec2(1.0f)));
  const auto position = workArea.position + glm::vec2(std::max(offset.x, workArea.size.x - size.x - offset.x), offset.y);
  ImGui::SetNextWindowPos({position.x, position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({size.x, size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(cameraPlacementFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kCameraPlacementWindow, &cameraPlacementVisible_) || !cameraPlacementVisible_) {
    ImGui::End();
    return std::nullopt;
  }

  using Kind = CameraPlacementUiActionKind;
  const auto *active = state.activeCandidate && *state.activeCandidate < state.candidates.size()
      ? &state.candidates[*state.activeCandidate] : nullptr;
  std::optional<CameraPlacementUiAction> action;
  const auto submit = [&action](CameraPlacementUiAction next) {
    if (!action)
      action = std::move(next);
  };
  if (!state.status.empty()) {
    if (state.statusIsError)
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.60f, 0.54f, 1.0f));
    ImGui::TextWrapped("%s", state.status.c_str());
    if (state.statusIsError)
      ImGui::PopStyleColor();
  }

  ImGui::BeginDisabled(state.busy);
  if (ImGui::RadioButton("3D overview", !state.cameraView) && state.cameraView)
    submit({.kind = Kind::OverviewView});
  PlaceOnSameLineIfItFits("Camera image", ImGui::GetFrameHeight());
  ImGui::BeginDisabled(!active);
  if (ImGui::RadioButton("Camera image", state.cameraView) && !state.cameraView)
    submit({.kind = Kind::CameraView});
  ImGui::EndDisabled();

  ImGui::SeparatorText("Cameras");
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::BeginCombo("##PlacementActiveCamera", active ? active->name.c_str() : "Select a candidate camera")) {
    for (std::size_t index = 0; index < state.candidates.size(); ++index) {
      ImGui::PushID(static_cast<int>(index));
      const bool selected = index == state.activeCandidate;
      if (ImGui::Selectable(state.candidates[index].name.c_str(), selected) && !selected)
        submit({.kind = Kind::SelectCamera, .candidateIndex = index});
      if (selected)
        ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }

  ImGui::BeginDisabled(!state.canAddViewport);
  if (ImGui::Button("Add viewport camera"))
    submit({.kind = Kind::AddViewportCamera});
  if (!state.canAddViewport && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Use a perspective viewport to place a candidate.");
  ImGui::EndDisabled();
  PlaceOnSameLineIfItFits("Remove camera");
  ImGui::BeginDisabled(!active);
  if (ImGui::Button("Remove camera") && active)
    submit({.kind = Kind::RemoveCamera, .candidateIndex = *state.activeCandidate});
  ImGui::EndDisabled();

  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::BeginDisabled(state.authoredCameras.empty());
  if (ImGui::BeginCombo("##PlacementAuthoredCamera", "Add authored camera…")) {
    for (const auto &camera : state.authoredCameras) {
      ImGui::PushID(static_cast<int>(camera.sourceNode));
      if (ImGui::Selectable(camera.name.c_str()))
        submit({.kind = Kind::AddAuthoredCamera, .sourceNode = camera.sourceNode});
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  if (state.authoredCameras.empty() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Load a glTF scene with an authored perspective camera.");
  ImGui::EndDisabled();

  if (active && ImGui::CollapsingHeader("Calibration")) {
    auto &draft = cameraPlacementCalibration_;
    if (!draft || draft->candidateIndex != *state.activeCandidate || draft->sourceName != active->name ||
        !SameLens(draft->sourceCalibration, active->calibration)) {
      draft = CameraPlacementCalibrationDraft{*state.activeCandidate, active->name, active->calibration,
                                              active->name, active->calibration};
    }
    ImGui::TextUnformatted("Camera name");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##PlacementCameraName", &draft->name);
    DrawCalibrationFields(draft->calibration);
    const bool dirty = draft->name != active->name || !SameLens(draft->calibration, active->calibration);
    ImGui::BeginDisabled(!dirty || draft->name.empty());
    if (ImGui::Button("Apply calibration"))
      submit({.kind = Kind::EditCalibration, .candidateIndex = *state.activeCandidate,
              .name = draft->name, .calibration = draft->calibration});
    ImGui::EndDisabled();
    PlaceOnSameLineIfItFits("Reset fields");
    ImGui::BeginDisabled(!dirty);
    if (ImGui::Button("Reset fields"))
      draft.reset();
    ImGui::EndDisabled();
  }

  ImGui::SeparatorText("Targets");
  if (state.targets.empty()) {
    ImGui::TextWrapped("Open a glTF label file under Files to choose targets.");
  } else {
    const auto selected = std::ranges::count(state.targets, true, &CameraPlacementUiTarget::selected);
    ImGui::Text("%zu selected", static_cast<std::size_t>(selected));
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##PlacementSearchTargets", "Search names or instance IDs", &cameraPlacementTargetSearch_);
    std::vector<const CameraPlacementUiTarget *> matches;
    for (const auto &target : state.targets) {
      if (MatchesTarget(target, cameraPlacementTargetSearch_))
        matches.push_back(&target);
    }
    if (matches.empty()) {
      ImGui::TextDisabled("No matching targets");
    } else {
      const float height = ImGui::GetFrameHeightWithSpacing() * static_cast<float>(std::min(matches.size(), std::size_t{6}));
      if (ImGui::BeginChild("##PlacementTargetList", {0.0f, height}, ImGuiChildFlags_Borders)) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(matches.size()));
        while (clipper.Step()) {
          for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const auto &target = *matches[static_cast<std::size_t>(row)];
            ImGui::PushID(static_cast<int>(target.instanceId));
            bool checked = target.selected;
            const auto label = target.name + "  |  " + std::to_string(target.instanceId) + "###Target";
            if (ImGui::Checkbox(label.c_str(), &checked))
              submit({.kind = Kind::ToggleTarget, .instanceId = target.instanceId});
            ImGui::SetItemTooltip("%s (instance %u)", target.name.c_str(), target.instanceId);
            ImGui::PopID();
          }
        }
      }
      ImGui::EndChild();
    }
  }

  ImGui::BeginDisabled(!state.canEvaluate);
  if (ImGui::Button("Evaluate visibility"))
    submit({.kind = Kind::Evaluate});
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (state.busy && state.status.empty())
    ImGui::TextDisabled("Evaluating visibility…");
  if (!state.candidates.empty()) {
    bool first = true;
    for (const auto &target : state.targets) {
      if (target.selected) {
        DrawTargetResults(state, target, first);
        first = false;
      }
    }
  }

  if (ImGui::CollapsingHeader("Files", state.targets.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0)) {
    const auto pathField = [](const char *label, const char *id, std::string &path) {
      ImGui::TextUnformatted(label);
      ImGui::SetNextItemWidth(-FLT_MIN);
      ImGui::InputTextWithHint(id, "Local file path", &path);
    };
    ImGui::BeginDisabled(state.busy);
    pathField("glTF labels", "##PlacementLabelsPath", cameraPlacementLabelsPath_);
    ImGui::BeginDisabled(cameraPlacementLabelsPath_.empty());
    if (ImGui::Button("Open labels"))
      submit({.kind = Kind::LoadLabels, .path = cameraPlacementLabelsPath_});
    ImGui::EndDisabled();
    pathField("Camera placement recipe", "##PlacementRecipePath", cameraPlacementRecipePath_);
    ImGui::BeginDisabled(cameraPlacementRecipePath_.empty());
    if (ImGui::Button("Open recipe")) {
      cameraPlacementCalibration_.reset();
      submit({.kind = Kind::LoadRecipe, .path = cameraPlacementRecipePath_});
    }
    PlaceOnSameLineIfItFits("Save recipe");
    ImGui::BeginDisabled(state.candidates.empty());
    if (ImGui::Button("Save recipe"))
      submit({.kind = Kind::SaveRecipe, .path = cameraPlacementRecipePath_});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    pathField("Sensor camera specification", "##PlacementSensorPath", cameraPlacementSensorPath_);
    ImGui::BeginDisabled(!active || cameraPlacementSensorPath_.empty());
    if (ImGui::Button("Export camera spec") && active)
      submit({.kind = Kind::ExportSensorSpec, .candidateIndex = *state.activeCandidate, .path = cameraPlacementSensorPath_});
    ImGui::EndDisabled();
    ImGui::EndDisabled();
  }

  ImGui::End();
  return action;
}

}  // namespace container::ui

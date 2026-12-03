#include "Container/utility/GuiManager.h"

#include "Container/robotics/CameraPlacement.h"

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

void DrawPlacementScalar(const char *label, ImGuiDataType type, void *value, const char *format) {
  ImGui::TableNextColumn();
  ImGui::TextUnformatted(label);
  ImGui::PushID(label);
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputScalar("##Value", type, value, nullptr, nullptr, format);
  ImGui::PopID();
}

void DrawCalibrationFields(robotics::SensorCameraSettings &calibration) {
  const bool wide = ImGui::GetContentRegionAvail().x >= 265.0f * ImGui::GetStyle().FontScaleDpi;
  if (!ImGui::BeginTable("##PlacementCalibrationFields", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame))
    return;

  DrawPlacementScalar("Image width (px)", ImGuiDataType_U32, &calibration.width, "%u");
  DrawPlacementScalar("Image height (px)", ImGuiDataType_U32, &calibration.height, "%u");
  DrawPlacementScalar("Focal length X (px)", ImGuiDataType_Double, &calibration.fx, "%.8g");
  DrawPlacementScalar("Focal length Y (px)", ImGuiDataType_Double, &calibration.fy, "%.8g");
  DrawPlacementScalar("Principal point X (px)", ImGuiDataType_Double, &calibration.cx, "%.8g");
  DrawPlacementScalar("Principal point Y (px)", ImGuiDataType_Double, &calibration.cy, "%.8g");
  DrawPlacementScalar("Near range (m)", ImGuiDataType_Double, &calibration.nearMeters, "%.8g");
  DrawPlacementScalar("Far range (m)", ImGuiDataType_Double, &calibration.farMeters, "%.8g");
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

std::optional<std::string> DrawTerrainLayerSelector(const char *label, const char *placeholder,
    const CameraPlacementUiState &state, const std::string &activeKey, bool surface) {
  const auto current = std::ranges::find(state.terrainLayers, activeKey, &CameraPlacementUiTerrainLayer::key);
  const char *preview = current != state.terrainLayers.end() ? current->name.c_str() : placeholder;
  std::optional<std::string> next;
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (!ImGui::BeginCombo(label, preview)) return next;
  if (surface && ImGui::Selectable("None", activeKey.empty()) && !activeKey.empty())
    next.emplace();
  for (const auto &layer : state.terrainLayers) {
    if (layer.surface != surface) continue;
    ImGui::PushID(layer.key.c_str());
    const bool selected = layer.key == activeKey;
    if (ImGui::Selectable(layer.name.c_str(), selected) && !selected) next = layer.key;
    if (selected) ImGui::SetItemDefaultFocus();
    ImGui::PopID();
  }
  ImGui::EndCombo();
  return next;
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
      ImGui::TableSetupColumn("Visible px", ImGuiTableColumnFlags_WidthFixed);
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

  if (state.weightedLayout && active) {
    bool included = active->includedInLayout;
    if (ImGui::Checkbox("Include in layout", &included))
      submit({.kind = Kind::SetCandidateIncluded, .candidateIndex = *state.activeCandidate, .enabled = included});
    ImGui::SetItemTooltip("Lens options at the same camera position count as one mounting point.");
  }

  if (!state.bim) {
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
  }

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

  if (state.outdoor) {
    ImGui::SeparatorText("Terrain scenarios");
    ImGui::TextUnformatted("Ground DTM");
    if (auto key = DrawTerrainLayerSelector("##PlacementGround", "Select ground", state, state.groundKey, false))
      submit({.kind = Kind::SelectGround, .path = std::move(*key)});
    if (std::ranges::find(state.terrainLayers, false, &CameraPlacementUiTerrainLayer::surface) == state.terrainLayers.end())
      ImGui::TextWrapped("Register a ground elevation raster in IFC Sources.");

    ImGui::TextUnformatted("Surface model");
    if (auto key = DrawTerrainLayerSelector("##PlacementSurface", "None", state, state.surfaceKey, true))
      submit({.kind = Kind::SelectSurface, .path = std::move(*key)});
    if (!state.surfaceKey.empty()) {
      auto &draft = cameraPlacementSurfaceDate_;
      if (!draft || draft->layerKey != state.surfaceKey || draft->sourceDate != state.surfaceDate)
        draft = CameraPlacementSurfaceDateDraft{state.surfaceKey, state.surfaceDate, state.surfaceDate};
      ImGui::TextUnformatted("Surface survey date");
      ImGui::SetNextItemWidth(-FLT_MIN);
      const bool enter = ImGui::InputTextWithHint("##PlacementSurfaceDate", "YYYY, YYYY-MM or YYYY-MM-DD", &draft->date,
          ImGuiInputTextFlags_EnterReturnsTrue);
      const bool dirty = draft->date != state.surfaceDate;
      ImGui::BeginDisabled(!dirty);
      const bool apply = ImGui::Button("Apply survey date");
      ImGui::EndDisabled();
      if (dirty && (enter || apply))
        submit({.kind = Kind::SetSurfaceDate, .path = draft->date});
    }
    bool includeSurface = state.includeSurface;
    ImGui::BeginDisabled(state.surfaceKey.empty());
    if (ImGui::Checkbox("Include surface model", &includeSurface))
      submit({.kind = Kind::SetIncludeSurface, .enabled = includeSurface});
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Use the ground DTM alone or include canopy and rooftop elevations from the selected surface model.");
  }

  ImGui::SeparatorText("Targets");
  if (state.targets.empty()) {
    ImGui::TextWrapped("%s", state.bim ? "No IFC targets available." : "Open a glTF label file under Files to choose targets.");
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

  if (!state.weightedLayout)
    cameraPlacementTargetDraft_.reset();
  if (state.weightedLayout) {
    auto &draft = cameraPlacementTargetDraft_;
    const auto setDraft = [&](const CameraPlacementUiTarget &target) {
      const CameraPlacementTargetRule rule{target.weight, target.minimumPixelsPerMetre,
                                          target.requiredFraction * 100.0, target.requiredViews};
      if (!draft || draft->instanceId != target.instanceId || draft->source != rule)
        draft = CameraPlacementTargetDraft{target.instanceId, rule, rule};
    };
    auto target = state.targets.end();
    if (draft)
      target = std::ranges::find_if(state.targets, [&](const auto &row) {
        return row.selected && row.instanceId == draft->instanceId;
      });
    if (target == state.targets.end())
      target = std::ranges::find(state.targets, true, &CameraPlacementUiTarget::selected);
    if (target == state.targets.end()) {
      draft.reset();
    } else if (ImGui::CollapsingHeader("Target requirements")) {
      setDraft(*target);
      ImGui::SetNextItemWidth(-FLT_MIN);
      if (ImGui::BeginCombo("##PlacementRequirementTarget", target->name.c_str())) {
        for (const auto &row : state.targets) {
          if (!row.selected) continue;
          ImGui::PushID(static_cast<int>(row.instanceId));
          const bool selected = row.instanceId == draft->instanceId;
          if (ImGui::Selectable(row.name.c_str(), selected))
            setDraft(row);
          if (selected) ImGui::SetItemDefaultFocus();
          ImGui::PopID();
        }
        ImGui::EndCombo();
      }

      auto &values = draft->values;
      const bool wide = ImGui::GetContentRegionAvail().x >= 320.0f * dpi;
      if (ImGui::BeginTable("##PlacementRequirementFields", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame)) {
        DrawPlacementScalar("Weight", ImGuiDataType_Double, &values.weight, "%.5g");
        DrawPlacementScalar("Minimum density (px/m)", ImGuiDataType_Double, &values.minimumPixelsPerMetre, "%.5g");
        DrawPlacementScalar("Distinct views", ImGuiDataType_U32, &values.requiredViews, "%u");
        DrawPlacementScalar("Required surface (%)", ImGuiDataType_Double, &values.requiredPercent, "%.5g");
        ImGui::EndTable();
      }
      constexpr double maxRequirement = 1'000'000.0;
      const bool valid = values.weight > 0.0 && values.weight <= maxRequirement &&
          values.minimumPixelsPerMetre >= 0.0 && values.minimumPixelsPerMetre <= maxRequirement &&
          values.requiredViews >= 1 && values.requiredViews <= robotics::kCameraPlacementMaxCandidates &&
          values.requiredPercent > 0.0 && values.requiredPercent <= 100.0;
      ImGui::BeginDisabled(!valid || values == draft->source);
      if (ImGui::Button("Apply requirements"))
        submit({.kind = Kind::EditTargetRequirement, .instanceId = draft->instanceId, .weight = values.weight,
                .minimumPixelsPerMetre = values.minimumPixelsPerMetre, .requiredViews = values.requiredViews,
                .requiredFraction = values.requiredPercent / 100.0});
      ImGui::EndDisabled();
      if (!valid)
        ImGui::TextWrapped("Use a weight above 0, density of at least 0, and a maximum of 1,000,000 for both. "
                          "Enter 1–%zu views and a surface percentage above 0 and up to 100.",
                          robotics::kCameraPlacementMaxCandidates);
    }
  }

  ImGui::BeginDisabled(!state.canEvaluate);
  if (ImGui::Button("Evaluate visibility"))
    submit({.kind = Kind::Evaluate});
  ImGui::EndDisabled();
  if (state.bim) {
    ImGui::SeparatorText("Camera layout");
    if (state.outdoor) {
      bool weighted = state.weightedLayout;
      if (ImGui::Checkbox("Weighted surface coverage", &weighted))
        submit({.kind = Kind::SetWeightedLayout, .enabled = weighted});
      ImGui::SetItemTooltip("Rank cameras using target weight, image density, and the number of views per surface sample.");
    }
    const auto maximum = static_cast<int>(robotics::kCameraPlacementMaxCandidates);
    auto budget = static_cast<int>(std::clamp(state.cameraBudget, std::size_t{1}, robotics::kCameraPlacementMaxCandidates));
    ImGui::TextUnformatted("Camera budget");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::SliderInt("##PlacementCameraBudget", &budget, 1, maximum, "%d", ImGuiSliderFlags_AlwaysClamp))
      submit({.kind = Kind::SetCameraBudget, .cameraBudget = static_cast<std::size_t>(budget)});
    if (state.weightedLayout) {
      ImGui::BeginDisabled(!state.canEvaluateAll);
      if (ImGui::Button("Evaluate all candidates"))
        submit({.kind = Kind::EvaluateAll});
      ImGui::EndDisabled();
      PlaceOnSameLineIfItFits("Optimize layout");
    }
    ImGui::BeginDisabled(!state.canOptimize);
    if (ImGui::Button("Optimize layout")) submit({.kind = Kind::Optimize});
    if (!state.canOptimize && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      ImGui::SetTooltip("Evaluate coverage before choosing a camera layout.");
    ImGui::EndDisabled();
  }
  ImGui::EndDisabled();
  if (state.bim) {
    if (!state.evaluationProgress.empty())
      ImGui::TextWrapped("%s", state.evaluationProgress.c_str());
    if (!state.estimatedCompute.empty()) {
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
      ImGui::TextWrapped("%s", state.estimatedCompute.c_str());
      ImGui::PopStyleColor();
    }
    for (const auto &row : state.layoutRows)
      ImGui::TextWrapped("%s", row.c_str());
  }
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
    if (!state.bim) {
      pathField("glTF labels", "##PlacementLabelsPath", cameraPlacementLabelsPath_);
      ImGui::BeginDisabled(cameraPlacementLabelsPath_.empty());
      if (ImGui::Button("Open labels"))
        submit({.kind = Kind::LoadLabels, .path = cameraPlacementLabelsPath_});
      ImGui::EndDisabled();
    }
    pathField("Camera placement recipe", "##PlacementRecipePath", cameraPlacementRecipePath_);
    ImGui::BeginDisabled(cameraPlacementRecipePath_.empty());
    if (ImGui::Button("Open recipe")) {
      cameraPlacementCalibration_.reset();
      cameraPlacementTargetDraft_.reset();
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
    if (state.weightedLayout) {
      ImGui::TextUnformatted("Layout export folder");
      ImGui::SetNextItemWidth(-FLT_MIN);
      ImGui::InputTextWithHint("##PlacementLayoutFolder", "Local folder path", &cameraPlacementLayoutFolder_);
      ImGui::BeginDisabled(!state.canExportLayout || cameraPlacementLayoutFolder_.empty());
      if (ImGui::Button("Export layout camera specs"))
        submit({.kind = Kind::ExportLayout, .path = cameraPlacementLayoutFolder_});
      ImGui::EndDisabled();
    }
    ImGui::EndDisabled();
  }

  ImGui::End();
  return action;
}

}  // namespace container::ui

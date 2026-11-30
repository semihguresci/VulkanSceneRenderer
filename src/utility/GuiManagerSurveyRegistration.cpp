#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <glm/gtc/quaternion.hpp>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <exception>
#include <utility>

namespace container::ui {

struct GuiManager::SurveyRegistrationPanelState {
  bool focus{};
  std::weak_ptr<const util::SurveyCloud> previousCloud;
  std::optional<util::SurveyRegistration> previousRegistration;
  std::string sourceKey, previousBoundSourceKey;
  std::string xyzPath, sidecarPath, previousSidecarPath, pickerError;
  util::SurveyProfile profile;
  uint32_t sampleIndex{};
  std::optional<util::SitePoint> inspectedProjectMetres;
  std::vector<util::SurveyLandmark> landmarks;
  std::optional<size_t> expandLandmark;
  util::SitePoint translationMetres{}, rotationDegrees{};
};

namespace {

constexpr char kSurveyWindow[] = "Survey Registration";
constexpr ImU32 kMarkerColor = IM_COL32(255, 210, 126, 255);
constexpr ImU32 kMarkerBackground = IM_COL32(15, 21, 30, 225);

bool HasSurveyExtension(std::string_view path, std::string_view extension) {
  if (path.size() < extension.size()) return false;
  return std::ranges::equal(path.substr(path.size() - extension.size()), extension, [](char lhs, char rhs) {
    if (lhs >= 'A' && lhs <= 'Z') lhs = static_cast<char>(lhs - 'A' + 'a');
    return lhs == rhs;
  });
}

bool FiniteSurveyPoint(const util::SitePoint& point) {
  return std::ranges::all_of(point, [](double coordinate) { return std::isfinite(coordinate); });
}

void SameLineIfSurveyButtonFits(const char* name) {
  const auto& style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(name).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
}

void EditSurveyPoint(const char* name, util::SitePoint& point) {
  ImGui::PushID(name);
  ImGui::TextUnformatted(name);
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::GetContentRegionAvail().x >= ImGui::GetFontSize() * 25.0f) {
    ImGui::InputScalarN("##XYZ", ImGuiDataType_Double, point.data(), 3, nullptr, nullptr, "%.15g");
  } else {
    constexpr std::array axes{"X", "Y", "Z"};
    for (size_t axis = 0; axis < axes.size(); ++axis) {
      ImGui::SetNextItemWidth(-ImGui::CalcTextSize(axes[axis]).x - ImGui::GetStyle().ItemInnerSpacing.x);
      ImGui::InputDouble(axes[axis], &point[axis], 0.0, 0.0, "%.15g");
    }
  }
  ImGui::PopID();
}

const char* SurveyAxisLabel(util::SurveyAxisOrder axes) {
  return axes == util::SurveyAxisOrder::EastingNorthingHeight ? "Easting, northing, height" : "XYZ with Y up";
}

void DrawSurveyPointValues(const char* label, const util::SitePoint& point) {
  ImGui::TextUnformatted(label);
  ImGui::TextWrapped("X %.15g   Y %.15g   Z %.15g", point[0], point[1], point[2]);
}

const char* SurveyMethodLabel(util::SurveyRegistrationMethod method) {
  switch (method) {
  case util::SurveyRegistrationMethod::Manual: return "Supplied pose";
  case util::SurveyRegistrationMethod::LandmarkFit: return "Landmark fit";
  case util::SurveyRegistrationMethod::Unregistered: return "Awaiting alignment";
  }
  return "Awaiting alignment";
}

void SetSurveyPoseDraft(const std::optional<util::SurveyRegistration>& registration,
    util::SitePoint& translation, util::SitePoint& rotation) {
  translation = rotation = {};
  if (!registration || registration->method == util::SurveyRegistrationMethod::Unregistered) return;
  const auto& m = registration->projectFromRebasedMetres;
  translation = {m[12], m[13], m[14]};
  const auto degrees = glm::degrees(glm::eulerAngles(glm::quat_cast(glm::dmat3(
      glm::dvec3{m[0], m[1], m[2]}, glm::dvec3{m[4], m[5], m[6]}, glm::dvec3{m[8], m[9], m[10]}))));
  rotation = {degrees.x, degrees.y, degrees.z};
}

void DrawSurveyFit(const util::SurveyRegistration& registration, const util::SurveyFit& fit, bool draftChanged) {
  ImGui::SeparatorText("Alignment report");
  ImGui::TextUnformatted(SurveyMethodLabel(registration.method));
  if (!registration.landmarks.empty()) {
    if (fit.fitRmsMetres) ImGui::TextWrapped("Fit RMS  %.8g m", *fit.fitRmsMetres);
    if (fit.checkRmsMetres) ImGui::TextWrapped("Held-out RMS  %.8g m", *fit.checkRmsMetres);
    ImGui::TextWrapped("Largest residual  %.8g m", fit.maximumMetres);
  }
  if (draftChanged) ImGui::TextWrapped("This report uses the applied landmark pairs.");
  const auto count = std::min(registration.landmarks.size(), fit.residuals.size());
  const bool wide = ImGui::GetContentRegionAvail().x >= 40.0f * ImGui::GetFontSize();
  if (count && ImGui::BeginTable("##SurveyResiduals", wide ? 4 : 3,
          ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
    ImGui::TableSetupColumn("Pair");
    ImGui::TableSetupColumn("Use");
    ImGui::TableSetupColumn("Residual XYZ (m)", ImGuiTableColumnFlags_WidthStretch);
    if (wide) ImGui::TableSetupColumn("Distance (m)");
    ImGui::TableHeadersRow();
    for (size_t index = 0; index < count; ++index) {
      const auto& residual = fit.residuals[index];
      ImGui::TableNextColumn();
      ImGui::Text("%zu", index + 1);
      ImGui::TableNextColumn();
      ImGui::TextUnformatted(registration.landmarks[index].checkOnly ? "Check" : "Fit");
      ImGui::TableNextColumn();
      const auto& delta = residual.deltaMetres;
      ImGui::TextWrapped("%.7g    %.7g    %.7g", delta[0], delta[1], delta[2]);
      if (wide) {
        ImGui::TableNextColumn();
        ImGui::Text("%.7g", residual.distanceMetres);
      } else {
        ImGui::TextWrapped("Distance %.7g m", residual.distanceMetres);
      }
    }
    ImGui::EndTable();
  }
  if (ImGui::TreeNode("Applied transform")) {
    const auto& matrix = registration.projectFromRebasedMetres;
    for (size_t row = 0; row < 4; ++row)
      ImGui::TextWrapped("%.12g   %.12g   %.12g   %.12g",
          matrix[row], matrix[row + 4], matrix[row + 8], matrix[row + 12]);
    ImGui::TreePop();
  }
}

} // namespace

void GuiManager::openSurveyRegistration() {
  surveyRegistrationVisible_ = true;
  if (!surveyRegistrationPanel_) surveyRegistrationPanel_ = std::make_shared<SurveyRegistrationPanelState>();
  surveyRegistrationPanel_->focus = true;
}

void GuiManager::drawSurveyRegistration(const GuiPanelBounds& workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !surveyRegistrationVisible_ || !surveyRegistrationPanel_) return;
  auto& local = *surveyRegistrationPanel_;
  local.inspectedProjectMetres.reset();
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto panel = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
      {workArea.position + glm::vec2(25.0f, 30.0f) * dpi, glm::vec2(600.0f, 620.0f) * dpi});
  ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(local.focus, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kSurveyWindow, &surveyRegistrationVisible_)) {
    ImGui::End();
    return;
  }

  const auto& state = ifcSourcesUiState_;
  const auto& survey = state.survey;
  const auto* registration = survey.registration ? &*survey.registration : nullptr;
  const bool changedCloud = local.previousCloud.lock() != survey.cloud;
  if (changedCloud) {
    local.previousCloud = survey.cloud;
    local.sampleIndex = 0;
    local.expandLandmark.reset();
    if (survey.cloud) local.xyzPath = util::pathToUtf8(survey.cloud->path);
  }
  if (changedCloud || local.previousRegistration != survey.registration) {
    const auto& before = local.previousRegistration;
    if (changedCloud || !before || !registration || before->landmarks != registration->landmarks)
      local.landmarks = registration ? registration->landmarks : std::vector<util::SurveyLandmark>{};
    if (changedCloud || !before || !registration || before->method != registration->method ||
        before->projectFromRebasedMetres != registration->projectFromRebasedMetres)
      SetSurveyPoseDraft(survey.registration, local.translationMetres, local.rotationDegrees);
    if (registration) local.profile = registration->profile;
    local.previousRegistration = survey.registration;
  }
  if (local.previousBoundSourceKey != survey.sourceKey) {
    local.previousBoundSourceKey = survey.sourceKey;
    if (!survey.sourceKey.empty()) local.sourceKey = survey.sourceKey;
  }
  if (local.previousSidecarPath != survey.registrationPath) {
    local.previousSidecarPath = survey.registrationPath;
    if (!survey.registrationPath.empty()) local.sidecarPath = survey.registrationPath;
  }

  const size_t sampleCount = survey.cloud ? survey.cloud->samples.size() : 0;
  const bool aligned = registration && registration->method != util::SurveyRegistrationMethod::Unregistered &&
                       survey.bindingValid;
  const auto submit = [&](IfcSourcesRequest request) {
    if (state.busy || ifcSourcesRequest_) return;
    local.pickerError.clear();
    queueIfcSourcesRequest(std::move(request));
  };
  const auto browse = [&](auto picker, std::string& path) {
    try {
      auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
      if (const auto selected = picker(owner)) path = util::pathToUtf8(*selected);
      local.pickerError.clear();
    } catch (const std::exception& error) {
      local.pickerError = error.what();
    }
  };

  const auto placedCount = std::ranges::count_if(state.rows, [](const auto& row) { return row.placed; });
  const auto target = [&]() -> const IfcSourcesUiRow* {
    const auto found = std::ranges::find_if(state.rows, [&](const auto& row) {
      return row.placed && (row.key == local.sourceKey || placedCount == 1);
    });
    return found == state.rows.end() ? nullptr : &*found;
  };
  const std::string_view boundKey = survey.sourceKey;

  if (survey.cloud) {
    const auto name = util::pathToUtf8(survey.cloud->path.filename());
    ImGui::TextWrapped("%s", name.c_str());
    ImGui::TextWrapped("%zu recorded samples   |   %zu in display subset", sampleCount, survey.displayedSamples);
  }
  if (state.busy || state.diagnosticIsError) ImGui::TextWrapped("%s", state.diagnostic.c_str());
  if (!survey.bindingDiagnostic.empty()) ImGui::TextWrapped("%s", survey.bindingDiagnostic.c_str());
  if (!local.pickerError.empty()) ImGui::TextWrapped("%s", local.pickerError.c_str());

  ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
  if (registration) {
    bool visible = registration->visible;
    ImGui::BeginDisabled(!survey.bindingValid);
    if (ImGui::Checkbox("Show survey points", &visible))
      submit({.command = IfcSourcesCommand::SetSurveyVisibility, .visible = visible});
    ImGui::EndDisabled();
  }
  if (survey.canUndo || survey.canRedo) {
    if (registration) SameLineIfSurveyButtonFits("Undo");
    ImGui::BeginDisabled(!survey.canUndo);
    if (ImGui::SmallButton("Undo")) submit({.command = IfcSourcesCommand::UndoSurvey});
    ImGui::EndDisabled();
    SameLineIfSurveyButtonFits("Redo");
    ImGui::BeginDisabled(!survey.canRedo);
    if (ImGui::SmallButton("Redo")) submit({.command = IfcSourcesCommand::RedoSurvey});
    ImGui::EndDisabled();
  }
  ImGui::EndDisabled();

  ImGui::TextUnformatted(registration ? "IFC source for import or open" : "Target IFC source");
  ImGui::SetNextItemWidth(-FLT_MIN);
  const auto* current = target();
  ImGui::BeginDisabled(placedCount == 0 || state.busy || ifcSourcesRequest_.has_value());
  if (ImGui::BeginCombo("##SurveyTarget", current ? current->name.c_str() : "Choose a placed IFC source")) {
    if (placedCount > 1 && ImGui::Selectable("Detect from sidecar", !current)) local.sourceKey.clear();
    for (const auto& row : state.rows) {
      if (!row.placed) continue;
      ImGui::PushID(row.key.c_str());
      const bool selected = current && current->key == row.key;
      if (ImGui::Selectable(row.name.c_str(), selected)) local.sourceKey = row.key;
      ImGui::SetItemTooltip("%s", row.path.c_str());
      if (selected) ImGui::SetItemDefaultFocus();
      ImGui::PopID();
    }
    ImGui::EndCombo();
  }
  ImGui::EndDisabled();
  if (!placedCount) {
    ImGui::TextWrapped("Place an IFC source before aligning a survey.");
    if (ImGui::SmallButton("Open IFC Sources")) openIfcSources();
  }

  const auto drawFiles = [&] {
    ImGui::SeparatorText("Measured XYZ samples");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##SurveyXyzPath", "Local .xyz file path", &local.xyzPath)) local.pickerError.clear();
    if (ImGui::SmallButton("Browse XYZ...")) browse(PickNativeSurveyXyzPath, local.xyzPath);

    ImGui::TextUnformatted("Input axis order");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::BeginCombo("##SurveyAxes", SurveyAxisLabel(local.profile.axes))) {
      for (const auto axes : {util::SurveyAxisOrder::EastingNorthingHeight, util::SurveyAxisOrder::XyzYUp}) {
        if (ImGui::Selectable(SurveyAxisLabel(axes), local.profile.axes == axes)) local.profile.axes = axes;
      }
      ImGui::EndCombo();
    }
    ImGui::TextUnformatted("Metres per source unit");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputDouble("##SurveyMetresPerUnit", &local.profile.metresPerUnit, 0.0, 0.0, "%.12g");
    ImGui::SetItemTooltip("Use 1 for metres, 0.01 for centimetres or 0.001 for millimetres.");
    const bool validScale = std::isfinite(local.profile.metresPerUnit) && local.profile.metresPerUnit > 0.0;
    current = target();
    ImGui::BeginDisabled(!HasSurveyExtension(local.xyzPath, ".xyz") || !validScale || !current);
    if (ImGui::Button("Load XYZ")) {
      submit({.command = IfcSourcesCommand::ImportSurvey, .sourceKey = current->key, .path = local.xyzPath,
          .visible = true, .surveyProfile = local.profile});
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText("Registration sidecar");
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##SurveySidecarPath", "Local .vsrsurvey path", &local.sidecarPath))
      local.pickerError.clear();
    if (ImGui::SmallButton("Browse sidecar...")) {
      browse([](GLFWwindow* owner) {
        return PickNativeSurveyRegistrationPath(owner, NativeSurveyRegistrationPickerMode::Open);
      }, local.sidecarPath);
    }
    SameLineIfSurveyButtonFits("Choose save path...");
    if (ImGui::SmallButton("Choose save path...")) {
      browse([](GLFWwindow* owner) {
        return PickNativeSurveyRegistrationPath(owner, NativeSurveyRegistrationPickerMode::Save);
      }, local.sidecarPath);
    }
    const bool validPath = HasSurveyExtension(local.sidecarPath, kSurveyRegistrationExtension);
    ImGui::BeginDisabled(!validPath || placedCount == 0);
    if (ImGui::Button("Open sidecar")) {
      submit({.command = IfcSourcesCommand::OpenSurvey, .sourceKey = current ? current->key : std::string{},
          .path = local.sidecarPath});
    }
    ImGui::EndDisabled();
    SameLineIfSurveyButtonFits("Save sidecar");
    ImGui::BeginDisabled(!validPath || !aligned);
    if (ImGui::Button("Save sidecar"))
      submit({.command = IfcSourcesCommand::SaveSurvey, .path = local.sidecarPath});
    ImGui::EndDisabled();
    if (survey.cloud && ImGui::SmallButton("Remove survey")) submit({.command = IfcSourcesCommand::RemoveSurvey});
  };

  const auto drawRegistration = [&] {
    if (!sampleCount || !registration) {
      ImGui::TextWrapped("Load measured XYZ samples from Files.");
      return;
    }

    DrawSurveyPointValues("Recorded origin", registration->origin);
    ImGui::TextWrapped("%s   |   1 source unit = %.12g m", SurveyAxisLabel(registration->profile.axes),
        registration->profile.metresPerUnit);
    std::optional<size_t> removeLandmark;
    ImGui::SeparatorText("Landmark pairs");
    ImGui::BeginDisabled(local.landmarks.size() >= util::kMaxSurveyLandmarks);
    if (ImGui::SmallButton("Add landmark")) {
      local.expandLandmark = local.landmarks.size();
      local.landmarks.push_back({.sampleIndex = local.sampleIndex});
    }
    ImGui::EndDisabled();

    const auto bound = std::ranges::find(state.rows, boundKey, &IfcSourcesUiRow::key);
    if (bound != state.rows.end()) ImGui::TextWrapped("Bound IFC source  %s", bound->name.c_str());
    const bool canAlign = survey.bindingValid && bound != state.rows.end();
    const bool canUsePickedPoint = canAlign && survey.pickedTargetProjectMetres;
    const bool canUseInspectedSample = local.sampleIndex < sampleCount;
    for (size_t index = 0; index < local.landmarks.size(); ++index) {
      auto& landmark = local.landmarks[index];
      ImGui::PushID(static_cast<int>(index));
      if (local.expandLandmark == index) {
        ImGui::SetNextItemOpen(true);
        local.expandLandmark.reset();
      }
      if (ImGui::TreeNodeEx("Landmark", 0, "Pair %zu  |  Sample %u%s", index + 1, landmark.sampleIndex,
              landmark.checkOnly ? "  |  Check" : "")) {
        ImGui::TextUnformatted("Sample index");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputScalar("##LandmarkSample", ImGuiDataType_U32, &landmark.sampleIndex);
        ImGui::SetItemTooltip("Zero-based index in the original XYZ file.");
        if (landmark.sampleIndex < sampleCount)
          DrawSurveyPointValues("Original sample", survey.cloud->samples[landmark.sampleIndex].xyz);
        ImGui::BeginDisabled(!canUseInspectedSample);
        if (ImGui::SmallButton("Use inspected sample")) landmark.sampleIndex = local.sampleIndex;
        ImGui::EndDisabled();
        EditSurveyPoint("Target project XYZ (m)", landmark.projectMetres);
        ImGui::BeginDisabled(!canUsePickedPoint);
        if (ImGui::SmallButton("Use picked IFC point")) landmark.projectMetres = *survey.pickedTargetProjectMetres;
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Uses the current viewport pick on the survey's IFC target.");
        ImGui::Checkbox("Held-out check", &landmark.checkOnly);
        ImGui::SetItemTooltip("Evaluate this pair after fitting the other landmarks.");
        SameLineIfSurveyButtonFits("Remove pair");
        if (ImGui::SmallButton("Remove pair")) removeLandmark = index;
        ImGui::TreePop();
      }
      ImGui::PopID();
    }
    if (removeLandmark) local.landmarks.erase(local.landmarks.begin() + *removeLandmark);
    const bool usableLandmarks = std::ranges::all_of(local.landmarks, [&](const auto& landmark) {
      return landmark.sampleIndex < sampleCount && FiniteSurveyPoint(landmark.projectMetres);
    });
    const size_t fitCount = std::ranges::count_if(local.landmarks, [](const auto& landmark) { return !landmark.checkOnly; });
    ImGui::TextWrapped("%zu fit pairs   |   %zu held-out checks", fitCount, local.landmarks.size() - fitCount);
    if (fitCount < 3) ImGui::TextWrapped("Use at least three non-collinear fit pairs.");
    if (!usableLandmarks) ImGui::TextWrapped("Check sample indices and finite target coordinates.");
    ImGui::BeginDisabled(!canAlign || !usableLandmarks || fitCount < 3);
    if (ImGui::Button("Fit landmarks"))
      submit({.command = IfcSourcesCommand::FitSurvey, .sourceKey = survey.sourceKey, .surveyLandmarks = local.landmarks});
    ImGui::EndDisabled();

    if (ImGui::CollapsingHeader("Supplied pose")) {
      EditSurveyPoint("Origin translation XYZ (m)", local.translationMetres);
      EditSurveyPoint("Rotation XYZ (degrees)", local.rotationDegrees);
      ImGui::TextWrapped("Rotations apply about X, then Y, then Z.");
      ImGui::BeginDisabled(!canAlign || !usableLandmarks ||
          !FiniteSurveyPoint(local.translationMetres) || !FiniteSurveyPoint(local.rotationDegrees));
      if (ImGui::Button("Apply supplied pose")) {
        try {
          submit({.command = IfcSourcesCommand::SetSurveyPose, .sourceKey = survey.sourceKey,
              .surveyLandmarks = local.landmarks,
              .surveyTransform = util::MakeSurveyPose(local.translationMetres, local.rotationDegrees)});
        } catch (const std::exception& error) {
          local.pickerError = error.what();
        }
      }
      ImGui::EndDisabled();
    }
    if (survey.fit) DrawSurveyFit(*registration, *survey.fit, local.landmarks != registration->landmarks);
  };

  const auto drawInspector = [&] {
    if (!sampleCount) {
      ImGui::TextWrapped("Load measured XYZ samples from Files.");
      return;
    }
    ImGui::TextWrapped("Samples 0 through %zu", sampleCount - 1);
    ImGui::TextUnformatted("Sample index");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputScalar("##InspectedSample", ImGuiDataType_U32, &local.sampleIndex);
    if (local.sampleIndex >= sampleCount) {
      ImGui::TextWrapped("Enter a sample index in the recorded range.");
      return;
    }
    const auto& sample = survey.cloud->samples[local.sampleIndex];
    DrawSurveyPointValues("Original XYZ (source units)", sample.xyz);
    if (sample.rgb) {
      const auto& rgb = *sample.rgb;
      ImGui::Text("RGB %u   %u   %u", static_cast<unsigned>(rgb[0]), static_cast<unsigned>(rgb[1]),
          static_cast<unsigned>(rgb[2]));
    }
    if (aligned) {
      try {
        local.inspectedProjectMetres = util::SurveyProjectPoint(*registration, sample.xyz);
        DrawSurveyPointValues("Project XYZ (metres)", *local.inspectedProjectMetres);
        if (ImGui::Button("Frame sample"))
          submit({.command = IfcSourcesCommand::LocateSurveySample, .surveySampleIndex = local.sampleIndex});
      } catch (const std::exception& error) {
        ImGui::TextWrapped("%s", error.what());
      }
    }
  };

  if (ImGui::BeginTabBar("##SurveyRegistrationTabs")) {
    if (ImGui::BeginTabItem("Files")) {
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      drawFiles();
      ImGui::EndDisabled();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Registration")) {
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      drawRegistration();
      ImGui::EndDisabled();
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Point inspector")) {
      ImGui::BeginDisabled(state.busy || ifcSourcesRequest_.has_value());
      drawInspector();
      ImGui::EndDisabled();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
  ImGui::End();
}

void GuiManager::drawSurveyRegistrationOverlay(const GuiPanelBounds& clipBounds,
    const glm::dmat4& viewProjection) const {
  const auto& survey = ifcSourcesUiState_.survey;
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || !surveyRegistrationVisible_ ||
      !surveyRegistrationPanel_ || !surveyRegistrationPanel_->inspectedProjectMetres ||
      !survey.bindingValid || !survey.registration ||
      survey.registration->method == util::SurveyRegistrationMethod::Unregistered ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;
  const auto index = surveyRegistrationPanel_->sampleIndex;
  const auto& project = *surveyRegistrationPanel_->inspectedProjectMetres;
  auto* viewport = ImGui::GetMainViewport();
  const auto point = renderer::ProjectMeasurementPoint(viewProjection, glm::dvec2(viewport->Size.x, viewport->Size.y),
      glm::dvec3{project[0], project[1], project[2]});
  if (!point) return;

  const ImRect clip({clipBounds.position.x, clipBounds.position.y},
      {clipBounds.position.x + clipBounds.size.x, clipBounds.position.y + clipBounds.size.y});
  const ImVec2 pixel{viewport->Pos.x + static_cast<float>(point->screenPixels.x),
      viewport->Pos.y + static_cast<float>(point->screenPixels.y)};
  if (!clip.Contains(pixel)) return;

  const float dpi = ImGui::GetStyle().FontScaleDpi;
  auto* draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(clip.Min, clip.Max, true);
  draw->AddCircle(pixel, 7.0f * dpi, kMarkerBackground, 0, 4.0f * dpi);
  draw->AddCircle(pixel, 7.0f * dpi, kMarkerColor, 0, 1.8f * dpi);
  draw->AddCircleFilled(pixel, 2.4f * dpi, kMarkerColor);
  char label[40];
  std::snprintf(label, sizeof label, "Survey sample %u", index);
  const auto text = ImGui::CalcTextSize(label);
  if (text.x + 8.0f * dpi < clipBounds.size.x && text.y + 4.0f * dpi < clipBounds.size.y) {
    const float x = pixel.x + (text.x + 16.0f * dpi < clip.Max.x - pixel.x ? 12.0f * dpi : -text.x - 12.0f * dpi);
    const ImVec2 start{std::clamp(x, clip.Min.x + 4.0f * dpi, clip.Max.x - text.x - 4.0f * dpi),
        std::clamp(pixel.y - text.y * 0.5f, clip.Min.y + 2.0f * dpi, clip.Max.y - text.y - 2.0f * dpi)};
    draw->AddRectFilled({start.x - 3.0f * dpi, start.y - dpi},
        {start.x + text.x + 3.0f * dpi, start.y + text.y + dpi}, kMarkerBackground, 3.0f * dpi);
    draw->AddText(start, kMarkerColor, label);
  }
  draw->PopClipRect();
}

} // namespace container::ui

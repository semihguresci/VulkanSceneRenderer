#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <exception>
#include <string>
#include <utility>

namespace container::ui {
namespace {

using Calibration = robotics::SensorCameraSettings;
using Action = PhotoRegistrationUiAction;
using Kind = PhotoRegistrationUiActionKind;

bool SameCalibration(const Calibration& a, const Calibration& b) {
  if (a.width != b.width || a.height != b.height || a.fx != b.fx || a.fy != b.fy ||
      a.cx != b.cx || a.cy != b.cy || a.nearMeters != b.nearMeters || a.farMeters != b.farMeters ||
      a.distortion.has_value() != b.distortion.has_value())
    return false;
  if (!a.distortion) return true;
  const auto& d = *a.distortion;
  const auto& e = *b.distortion;
  return d.k1 == e.k1 && d.k2 == e.k2 && d.p1 == e.p1 && d.p2 == e.p2 && d.k3 == e.k3;
}

Calibration InitialCalibration(const PhotoRegistrationUiState& state) {
  if (state.calibration) return *state.calibration;
  return {.width = state.width, .height = state.height, .fx = 0, .fy = 0,
          .cx = state.width * .5, .cy = state.height * .5, .farMeters = 1000};
}

void DrawCalibrationFields(Calibration& draft) {
  const bool wide = ImGui::GetContentRegionAvail().x > 270.f * ImGui::GetStyle().FontScaleDpi;
  if (!ImGui::BeginTable("##PhotoCalibration", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame)) return;
  const auto input = [](const char* label, ImGuiDataType type, void* value, const char* format) {
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(label);
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputScalar("##Value", type, value, nullptr, nullptr, format);
    ImGui::PopID();
  };
  input("Calibration width (px)", ImGuiDataType_U32, &draft.width, "%u");
  input("Calibration height (px)", ImGuiDataType_U32, &draft.height, "%u");
  input("Focal length X (px)", ImGuiDataType_Double, &draft.fx, "%.8g");
  input("Focal length Y (px)", ImGuiDataType_Double, &draft.fy, "%.8g");
  input("Principal point X (px)", ImGuiDataType_Double, &draft.cx, "%.8g");
  input("Principal point Y (px)", ImGuiDataType_Double, &draft.cy, "%.8g");
  input("Near clip (m)", ImGuiDataType_Double, &draft.nearMeters, "%.8g");
  input("Far clip (m)", ImGuiDataType_Double, &draft.farMeters, "%.8g");
  ImGui::EndTable();

  bool useDistortion = draft.distortion.has_value();
  if (ImGui::Checkbox("Brown–Conrady distortion", &useDistortion)) {
    if (useDistortion) draft.distortion.emplace();
    else draft.distortion.reset();
  }
  if (!draft.distortion ||
      !ImGui::BeginTable("##PhotoDistortion", wide ? 2 : 1, ImGuiTableFlags_SizingStretchSame)) return;
  auto& distortion = *draft.distortion;
  input("Radial k1", ImGuiDataType_Double, &distortion.k1, "%.8g");
  input("Radial k2", ImGuiDataType_Double, &distortion.k2, "%.8g");
  input("Tangential p1", ImGuiDataType_Double, &distortion.p1, "%.8g");
  input("Tangential p2", ImGuiDataType_Double, &distortion.p2, "%.8g");
  input("Radial k3", ImGuiDataType_Double, &distortion.k3, "%.8g");
  ImGui::EndTable();
}

bool ImageContains(glm::dvec2 pixel, const PhotoRegistrationUiState& state) {
  return pixel.x >= 0 && pixel.y >= 0 && pixel.x < state.width && pixel.y < state.height;
}

void SameLineIfFits(const char* label) {
  const auto& style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + ImGui::CalcTextSize(label).x +
      2.f * style.FramePadding.x <= right)
    ImGui::SameLine();
}

ImU32 PairColor(const PhotoRegistrationUiPair& pair) {
  if (pair.checkOnly) return IM_COL32(92, 195, 220, 255);
  if (!pair.residual) return IM_COL32(210, 221, 239, 255);
  return pair.residual->inlier ? IM_COL32(124, 215, 165, 255) : IM_COL32(255, 164, 107, 255);
}

void DrawPhotoCanvas(const PhotoRegistrationUiState& state, float zoom,
                     std::optional<glm::dvec2>& pendingPixel) {
  if (!state.photoTextureId || state.width == 0 || state.height == 0) return;

  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const float availableWidth = std::max(ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize, 1.f);
  const float aspect = static_cast<float>(state.width) / static_cast<float>(state.height);
  const float fitHeight = std::min(availableWidth / aspect, 290.f * dpi);
  const ImVec2 imageSize{aspect * fitHeight * zoom, fitHeight * zoom};
  const float boxHeight = std::max(95.f * dpi, fitHeight + 2.f * ImGui::GetStyle().WindowPadding.y);
  if (ImGui::BeginChild("##PhotoCanvas", {0, boxHeight}, ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar)) {
    const ImVec2 corner = ImGui::GetCursorScreenPos();
    const ImVec2 end{corner.x + imageSize.x, corner.y + imageSize.y};
    ImGui::InvisibleButton("Pick photo landmark", imageSize);
    auto& draw = *ImGui::GetWindowDrawList();
    draw.AddImage(static_cast<ImTextureID>(state.photoTextureId), corner, end);
    draw.PushClipRect(corner, end, true);

    if (ImGui::IsItemHovered()) {
      const auto mouse = ImGui::GetIO().MousePos;
      const glm::dvec2 pixel{(mouse.x - corner.x) * state.width / imageSize.x,
                             (mouse.y - corner.y) * state.height / imageSize.y};
      if (ImageContains(pixel, state)) {
        ImGui::SetTooltip("Image pixel %.1f, %.1f", pixel.x, pixel.y);
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) pendingPixel = pixel;
      }
    }

    const auto toScreen = [&](glm::dvec2 pixel) {
      return ImVec2{corner.x + static_cast<float>(pixel.x / state.width * imageSize.x),
                    corner.y + static_cast<float>(pixel.y / state.height * imageSize.y)};
    };
    for (std::size_t index = 0; index < state.pairs.size(); ++index) {
      const auto& pair = state.pairs[index];
      if (!ImageContains(pair.imagePixel, state)) continue;
      const auto position = toScreen(pair.imagePixel);
      const auto color = PairColor(pair);
      if (pair.residual && pair.residual->projectable && ImageContains(pair.residual->projectedPixel, state)) {
        const auto projected = toScreen(pair.residual->projectedPixel);
        draw.AddLine(position, projected, color, 1.5f * dpi);
        draw.AddCircle(projected, 3.f * dpi, color, 0, dpi);
      }
      draw.AddCircleFilled(position, 4.f * dpi, color);
      draw.AddCircle(position, 4.f * dpi, IM_COL32(12, 19, 28, 255), 0, dpi);
      const auto label = std::to_string(index + 1);
      draw.AddText({position.x + 6.f * dpi, position.y - 7.f * dpi}, color, label.c_str());
    }
    if (pendingPixel && ImageContains(*pendingPixel, state)) {
      const auto position = toScreen(*pendingPixel);
      draw.AddCircle(position, 6.f * dpi, IM_COL32(255, 226, 110, 255), 0, 2.f * dpi);
    }
    draw.PopClipRect();
  }
  ImGui::EndChild();
}

std::optional<Action> DrawPairs(const std::vector<PhotoRegistrationUiPair>& pairs) {
  std::optional<Action> action;
  if (pairs.empty() || !ImGui::BeginTable("##PhotoLandmarkPairs", 4,
      ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) return action;
  ImGui::TableSetupColumn("Landmark", ImGuiTableColumnFlags_WidthStretch);
  ImGui::TableSetupColumn("Check", ImGuiTableColumnFlags_WidthFixed);
  ImGui::TableSetupColumn("Error", ImGuiTableColumnFlags_WidthFixed);
  ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
  ImGui::TableHeadersRow();
  for (std::size_t index = 0; index < pairs.size(); ++index) {
    const auto& pair = pairs[index];
    ImGui::PushID(static_cast<int>(index));
    ImGui::TableNextColumn();
    ImGui::TextWrapped("%zu. %s", index + 1, pair.landmark.c_str());
    ImGui::TextDisabled("%.1f, %.1f px", pair.imagePixel.x, pair.imagePixel.y);
    ImGui::TableNextColumn();
    bool checkOnly = pair.checkOnly;
    if (ImGui::Checkbox("##HeldOut", &checkOnly))
      action = Action{.kind = Kind::SetCheckOnly, .pairIndex = index, .enabled = checkOnly};
    ImGui::SetItemTooltip("Withhold this landmark from the pose fit and measure its reprojection error.");
    ImGui::TableNextColumn();
    if (!pair.residual) {
      ImGui::TextDisabled("Pending");
    } else if (!pair.residual->projectable) {
      ImGui::TextDisabled("No projection");
    } else {
      ImGui::PushStyleColor(ImGuiCol_Text, PairColor(pair));
      ImGui::Text("%.2f px", pair.residual->errorPixels);
      ImGui::PopStyleColor();
      if (!pair.checkOnly && !pair.residual->inlier) ImGui::TextDisabled("Outlier");
    }
    ImGui::TableNextColumn();
    if (ImGui::SmallButton("Remove")) action = Action{.kind = Kind::RemovePair, .pairIndex = index};
    ImGui::PopID();
  }
  ImGui::EndTable();
  return action;
}

} // namespace

void GuiManager::openPhotoRegistration() {
  photoRegistrationVisible_ = true;
  photoRegistrationFocus_ = true;
}

std::optional<PhotoRegistrationUiAction> GuiManager::drawPhotoRegistrationWindow(
    const GuiPanelBounds& workArea, const PhotoRegistrationUiState& state) {
  if (!initialized_ || !imguiFrameOpen_ || !photoRegistrationVisible_) return std::nullopt;

  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto* controls = ImGui::FindWindowByName("Scene Controls");
  const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID dock = controls ? controls->DockId : settings ? settings->DockId : 0;
  if (dock) ImGui::SetNextWindowDockID(dock, ImGuiCond_FirstUseEver);
  const auto panel = constrainGuiPanelToWorkArea(workArea.position, workArea.size,
      {workArea.position + glm::vec2(16.f * dpi), glm::vec2(470.f, 710.f) * dpi});
  ImGui::SetNextWindowPos({panel.position.x, panel.position.y}, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({panel.size.x, panel.size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(photoRegistrationFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kPhotoRegistrationWindow, &photoRegistrationVisible_) || !photoRegistrationVisible_) {
    ImGui::End();
    return std::nullopt;
  }

  std::optional<Action> action;
  const auto submit = [&](Action next) {
    if (!action) action = std::move(next);
  };
  const auto browse = [&](auto picker, std::string& path, Kind kind) {
    photoRegistrationPickerError_.clear();
    try {
      auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
      if (auto result = picker(owner)) {
        path = util::pathToUtf8(*result);
        submit({.kind = kind, .path = path});
      }
    } catch (const std::exception& error) {
      photoRegistrationPickerError_ = error.what();
    }
  };

  ImGui::BeginDisabled(state.busy);
  if (ImGui::Button("Open photograph…"))
    browse(PickNativeSitePhotoPath, photoRegistrationPhotoPath_, Kind::LoadPhoto);
  SameLineIfFits("Open registration…");
  if (ImGui::Button("Open registration…"))
    browse([](GLFWwindow* owner) { return PickNativePhotoRegistrationPath(owner, NativePhotoRegistrationPickerMode::Open); },
           photoRegistrationDocumentPath_, Kind::LoadRegistration);
  if (state.hasPose && ImGui::Button("Save registration…"))
    browse([](GLFWwindow* owner) { return PickNativePhotoRegistrationPath(owner, NativePhotoRegistrationPickerMode::Save); },
           photoRegistrationDocumentPath_, Kind::SaveRegistration);
  if (ImGui::TreeNode("File paths")) {
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##PhotoPath", "PNG or JPEG path", &photoRegistrationPhotoPath_, ImGuiInputTextFlags_EnterReturnsTrue) &&
        !photoRegistrationPhotoPath_.empty()) {
      photoRegistrationPickerError_.clear();
      submit({.kind = Kind::LoadPhoto, .path = photoRegistrationPhotoPath_});
    }
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputTextWithHint("##PhotoRegistrationFile", ".vsrphotoregistration path", &photoRegistrationDocumentPath_,
                                ImGuiInputTextFlags_EnterReturnsTrue) && !photoRegistrationDocumentPath_.empty()) {
      photoRegistrationPickerError_.clear();
      submit({.kind = Kind::LoadRegistration, .path = photoRegistrationDocumentPath_});
    }
    if (state.hasPose && !photoRegistrationDocumentPath_.empty() && ImGui::Button("Save at path")) {
      photoRegistrationPickerError_.clear();
      submit({.kind = Kind::SaveRegistration, .path = photoRegistrationDocumentPath_});
    }
    ImGui::TreePop();
  }
  if (!photoRegistrationPickerError_.empty()) ImGui::TextWrapped("%s", photoRegistrationPickerError_.c_str());
  if (!state.status.empty()) {
    if (state.statusIsError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, .60f, .54f, 1.f));
    ImGui::TextWrapped("%s", state.status.c_str());
    if (state.statusIsError) ImGui::PopStyleColor();
  }
  if (state.width == 0 || state.height == 0) {
    ImGui::EndDisabled();
    ImGui::End();
    return action;
  }

  if (!photoRegistrationCalibration_ || state.imageGeneration != photoRegistrationImageGeneration_) {
    photoRegistrationImageGeneration_ = state.imageGeneration;
    photoRegistrationCalibration_ = InitialCalibration(state);
    photoRegistrationPendingPixel_.reset();
    photoRegistrationZoom_ = 1.f;
    photoRegistrationWipe_ = .5f;
  }

  auto& draft = *photoRegistrationCalibration_;
  const bool calibrationOpen = ImGui::CollapsingHeader("Calibration", state.calibration ? 0 : ImGuiTreeNodeFlags_DefaultOpen);
  if (calibrationOpen) {
    ImGui::TextWrapped("Match the encoded image grid at %u × %u pixels. Pixel coordinates start at the top-left edge.",
                       state.width, state.height);
    ImGui::TextWrapped("Use the matching calibration after any rotation, crop or resize.");
    DrawCalibrationFields(draft);
  }
  const bool calibrationDirty = !state.calibration || !SameCalibration(draft, *state.calibration);
  if (calibrationOpen) {
    ImGui::BeginDisabled(!calibrationDirty);
    if (ImGui::Button("Apply calibration")) submit({.kind = Kind::SetCalibration, .calibration = draft});
    SameLineIfFits("Reset fields");
    if (ImGui::Button("Reset fields")) draft = InitialCalibration(state);
    ImGui::EndDisabled();
  }

  ImGui::SeparatorText("Landmarks");
  ImGui::TextWrapped("%s  |  %u × %u", state.photoName.c_str(), state.width, state.height);
  ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * .66f);
  ImGui::SliderFloat("Photo zoom", &photoRegistrationZoom_, 1.f, 32.f, "%.1fx",
                     ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
  DrawPhotoCanvas(state, photoRegistrationZoom_, photoRegistrationPendingPixel_);
  ImGui::TextWrapped("Click a point in the photo, pick the matching IFC point in the viewport, then add the pair.");

  if (photoRegistrationPendingPixel_) {
    auto& pixel = *photoRegistrationPendingPixel_;
    const float fieldWidth = std::max(40.f, ImGui::GetContentRegionAvail().x * .24f);
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputDouble("X (px)", &pixel.x, 0, 0, "%.2f");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(fieldWidth);
    ImGui::InputDouble("Y (px)", &pixel.y, 0, 0, "%.2f");
  }
  if (!state.pickedLandmark.empty()) ImGui::TextWrapped("IFC point: %s", state.pickedLandmark.c_str());
  else ImGui::TextDisabled("No IFC point picked");
  ImGui::Checkbox("Use next pair as a check point", &photoRegistrationCheckOnly_);
  ImGui::BeginDisabled(!state.canPair || calibrationDirty || !photoRegistrationPendingPixel_ ||
      !ImageContains(photoRegistrationPendingPixel_.value_or(glm::dvec2(-1.0)), state) ||
      state.pairs.size() >= robotics::kPhotoRegistrationMaxPoints);
  if (ImGui::Button("Add landmark pair")) {
    submit({.kind = Kind::AddPair, .pixel = *photoRegistrationPendingPixel_, .enabled = photoRegistrationCheckOnly_});
    photoRegistrationPendingPixel_.reset();
  }
  ImGui::EndDisabled();
  if (auto pairAction = DrawPairs(state.pairs)) submit(std::move(*pairAction));

  const auto fitCount = static_cast<std::size_t>(std::ranges::count(state.pairs, false, &PhotoRegistrationUiPair::checkOnly));
  ImGui::TextWrapped("%zu fit points  |  %zu check points", fitCount, state.pairs.size() - fitCount);
  ImGui::BeginDisabled(calibrationDirty || fitCount < robotics::kPhotoRegistrationMinFitPoints);
  if (ImGui::Button("Solve camera pose")) submit({.kind = Kind::Solve});
  if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
    ImGui::SetTooltip("Use at least six fit points spread across the image and at different depths.");
  ImGui::EndDisabled();

  if (state.inlierRmsPixels) ImGui::Text("Fit RMS %.2f px  |  %zu inliers", *state.inlierRmsPixels, state.inlierCount);
  if (state.checkRmsPixels) ImGui::Text("Held-out RMS %.2f px", *state.checkRmsPixels);
  ImGui::BeginDisabled((!state.hasPose || calibrationDirty) && !state.preview);
  if (ImGui::Button(state.preview ? "Return to editor camera" : "Compare photo and model"))
    submit({.kind = Kind::SetPreview, .enabled = !state.preview});
  ImGui::EndDisabled();
  if (state.preview) {
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * .66f);
    ImGui::SliderFloat("Photo wipe", &photoRegistrationWipe_, 0.f, 1.f, "%.2f");
    ImGui::SetItemTooltip("Move the divider between the rectified photograph and the model.");
  }

  ImGui::EndDisabled();
  ImGui::End();
  return action;
}

void GuiManager::drawPhotoRegistrationViewportOverlay(
    const GuiPanelBounds& bounds, const PhotoRegistrationUiState& state) const {
  if (!initialized_ || !imguiFrameOpen_ || !photoRegistrationVisible_ || !state.preview || !state.previewTextureId ||
      photoRegistrationWipe_ <= 0.f || bounds.size.x <= 0.f || bounds.size.y <= 0.f) return;

  auto* viewport = ImGui::GetMainViewport();
  const auto& rect = state.viewportPhotoRect;
  const float left = viewport->Pos.x + rect.x * viewport->Size.x;
  const float top = viewport->Pos.y + rect.y * viewport->Size.y;
  const float right = viewport->Pos.x + rect.z * viewport->Size.x;
  const float bottom = viewport->Pos.y + rect.w * viewport->Size.y;
  const float wipe = left + (right - left) * photoRegistrationWipe_;
  const ImVec2 clipMin{std::max(left, bounds.position.x), std::max(top, bounds.position.y)};
  const ImVec2 clipMax{std::min(wipe, bounds.position.x + bounds.size.x),
                       std::min(bottom, bounds.position.y + bounds.size.y)};
  if (clipMax.x <= clipMin.x || clipMax.y <= clipMin.y) return;

  auto& draw = *ImGui::GetBackgroundDrawList(viewport);
  draw.PushClipRect(clipMin, clipMax, true);
  draw.AddImage(static_cast<ImTextureID>(state.previewTextureId), {left, top}, {right, bottom});
  draw.PopClipRect();
  if (photoRegistrationWipe_ < 1.f && wipe > clipMin.x && wipe <= clipMax.x)
    draw.AddLine({wipe, clipMin.y}, {wipe, clipMax.y}, IM_COL32(224, 232, 247, 230), 1.0f);
}

} // namespace container::ui

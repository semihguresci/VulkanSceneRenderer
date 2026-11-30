#include "Container/utility/GuiManager.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace container::ui {
namespace {

constexpr ImU32 kMovingColor = IM_COL32(105, 208, 255, 255);
constexpr ImU32 kFixedColor = IM_COL32(255, 195, 106, 255);
constexpr ImU32 kPreviewColor = IM_COL32(118, 233, 179, 255);
constexpr ImU32 kOverlayBackground = IM_COL32(11, 18, 27, 235);

void DrawAlignmentWitness(const char *label, const std::optional<ComponentAlignmentWitness> &witness, ImU32 color) {
  ImGui::PushStyleColor(ImGuiCol_Text, color);
  ImGui::TextUnformatted(label);
  ImGui::PopStyleColor();
  if (!witness) {
    ImGui::TextDisabled("Awaiting geometry pick");
    return;
  }
  ImGui::TextWrapped("%s", witness->occurrenceLabel.c_str());
  const auto point = witness->worldPosition;
  ImGui::TextWrapped("Renderer point X / Y / Z  %.8g, %.8g, %.8g", point.x, point.y, point.z);
  if (witness->worldDirection) {
    const auto direction = *witness->worldDirection;
    ImGui::TextWrapped("Unit direction X / Y / Z  %.5g, %.5g, %.5g", direction.x, direction.y, direction.z);
  }
}

bool AlignmentEscapePressed() {
  return ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::IsAnyItemActive() &&
      !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup) && ImGui::IsKeyPressed(ImGuiKey_Escape, false);
}

}  // namespace

void GuiManager::setComponentAlignmentUiState(ComponentAlignmentUiState state) {
  componentAlignmentState_ = std::move(state);
}

void GuiManager::openComponentAlignment() {
  componentAlignmentVisible_ = true;
  componentAlignmentFocus_ = true;
}

void GuiManager::drawComponentAlignment(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !componentAlignmentVisible_)
    return;
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto offset = glm::vec2(16.0f * dpi);
  const auto size = glm::min(glm::vec2(430.0f, 650.0f) * dpi, glm::max(workArea.size - 2.0f * offset, glm::vec2(1.0f)));
  const auto position = workArea.position + glm::vec2(std::max(offset.x, workArea.size.x - size.x - offset.x), offset.y);
  ImGui::SetNextWindowPos({position.x, position.y}, ImGuiCond_FirstUseEver);
  const auto* controls = ImGui::FindWindowByName("Scene Controls");
  const auto* savedControls = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
  const ImGuiID toolsDock = controls ? controls->DockId : savedControls ? savedControls->DockId : 0;
  if (toolsDock && ImGui::DockBuilderGetNode(toolsDock))
    ImGui::SetNextWindowDockID(toolsDock, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({size.x, size.y}, ImGuiCond_FirstUseEver);
  if (std::exchange(componentAlignmentFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  const auto &state = componentAlignmentState_;
  auto options = state.options;
  const auto submit = [&](ComponentAlignmentCommand command) {
    componentAlignmentRequest_ = ComponentAlignmentRequest{command, options};
  };
  const bool draw = ImGui::Begin("Align components", &componentAlignmentVisible_);
  if (!componentAlignmentVisible_) {
    if (state.active)
      submit(ComponentAlignmentCommand::Cancel);
    ImGui::End();
    return;
  }
  if (!draw) {
    ImGui::End();
    return;
  }
  const bool escape = AlignmentEscapePressed();

  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError)
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{1.0f, 0.60f, 0.54f, 1.0f});
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError)
      ImGui::PopStyleColor();
  }
  if (!state.active) {
    if (!state.selectedOccurrenceLabel.empty())
      ImGui::TextWrapped("Selected occurrence  %s", state.selectedOccurrenceLabel.c_str());
    if (!state.canStart && state.diagnostic.empty())
      ImGui::TextWrapped("Select an editable glTF occurrence to move.");
    ImGui::BeginDisabled(!state.canStart || componentAlignmentRequest_.has_value());
    if (ImGui::Button("Start alignment"))
      submit(ComponentAlignmentCommand::Begin);
    ImGui::EndDisabled();
    ImGui::End();
    return;
  }

  ImGui::TextWrapped("Moving occurrence  %s", state.movingOccurrenceLabel.c_str());
  const bool picking = componentAlignmentOwnsViewport();
  int mode = static_cast<int>(options.mode);
  ImGui::BeginDisabled(picking || componentAlignmentRequest_.has_value());
  ImGui::TextUnformatted("Reference type");
  ImGui::SetNextItemWidth(-FLT_MIN);
  bool changed = ImGui::Combo("##AlignmentMode", &mode, "Points\0Straight edges\0Planar faces\0");
  if (changed) {
    options.mode = static_cast<ComponentAlignmentMode>(mode);
    options.reverse = false;
    options.offsetMeters = 0.0;
  }
  const bool points = options.mode == ComponentAlignmentMode::Points;
  const bool faces = options.mode == ComponentAlignmentMode::PlanarFaces;
  const bool calibrated = state.metersPerRendererUnit && std::isfinite(*state.metersPerRendererUnit) &&
      *state.metersPerRendererUnit > 0.0;

  if (points) {
    ImGui::TextWrapped("The picked points coincide. The component keeps its rotation.");
  } else {
    changed |= ImGui::Checkbox(faces ? "Reverse normal" : "Reverse edge direction", &options.reverse);
    ImGui::TextWrapped("%s", faces ? "The shortest rotation mates opposing normals. Reverse makes them point the same way."
                                  : "The shortest rotation matches the picked edge directions. Reverse makes them oppose.");
    ImGui::TextUnformatted("Display units");
    int unit = static_cast<int>(componentAlignmentDisplayUnit_);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::Combo("##AlignmentUnits", &unit, "Metres (m)\0Centimetres (cm)\0Millimetres (mm)\0"))
      componentAlignmentDisplayUnit_ = static_cast<renderer::MeasurementDisplayUnit>(unit);
    const auto display = renderer::GetMeasurementDisplayUnits(componentAlignmentDisplayUnit_, true);
    ImGui::Text("Signed offset (%s)", display.suffix);
    double offsetValue = options.offsetMeters * display.multiplier;
    ImGui::BeginDisabled(!calibrated);
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputDouble("##AlignmentOffset", &offsetValue, 0.0, 0.0, "%.10g") && std::isfinite(offsetValue)) {
      options.offsetMeters = offsetValue / display.multiplier;
      changed = true;
    }
    ImGui::EndDisabled();
    if (calibrated) {
      ImGui::TextWrapped("%s", faces ? "Positive offset follows the fixed face’s winding normal."
                                    : "Positive offset follows the fixed edge’s world-coordinate order.");
    } else {
      ImGui::TextWrapped("A known shared scale is required for a nonzero offset.");
      if (options.offsetMeters != 0.0 && ImGui::SmallButton("Reset offset")) {
        options.offsetMeters = 0.0;
        changed = true;
      }
    }
  }
  ImGui::EndDisabled();
  if (changed)
    submit(ComponentAlignmentCommand::Options);

  ImGui::SeparatorText("References");
  DrawAlignmentWitness("Moving geometry", state.moving, kMovingColor);
  ImGui::BeginDisabled(state.picking == ComponentAlignmentTarget::Moving || componentAlignmentRequest_.has_value());
  if (ImGui::Button("Pick moving geometry"))
    submit(ComponentAlignmentCommand::PickMoving);
  ImGui::EndDisabled();
  ImGui::Spacing();
  DrawAlignmentWitness("Fixed geometry", state.fixed, kFixedColor);
  ImGui::BeginDisabled(!state.moving || state.picking == ComponentAlignmentTarget::Fixed || componentAlignmentRequest_.has_value());
  if (ImGui::Button("Pick fixed geometry"))
    submit(ComponentAlignmentCommand::PickFixed);
  ImGui::EndDisabled();
  if (state.picking == ComponentAlignmentTarget::Moving)
    ImGui::TextWrapped("Click the moving occurrence in the viewport.");
  if (state.picking == ComponentAlignmentTarget::Fixed)
    ImGui::TextWrapped("Click another occurrence in the viewport.");

  if (!picking && !changed && state.preview) {
    ImGui::SeparatorText("Transform preview");
    const auto display = renderer::GetMeasurementDisplayUnits(componentAlignmentDisplayUnit_, calibrated);
    const auto translation = state.preview->translationWorld * (calibrated ? *state.metersPerRendererUnit : 1.0) * display.multiplier;
    ImGui::TextWrapped("World translation X / Y / Z  %.7g, %.7g, %.7g %s",
                       translation.x, translation.y, translation.z, display.suffix);
    ImGui::TextWrapped("World rotation  %.6g°", state.preview->rotationDegrees);
  }
  ImGui::BeginDisabled(picking || !state.canApply || !state.preview || componentAlignmentRequest_.has_value());
  if (ImGui::Button("Apply alignment"))
    submit(ComponentAlignmentCommand::Apply);
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel") || escape)
    submit(ComponentAlignmentCommand::Cancel);
  ImGui::End();
}

void GuiManager::drawComponentAlignmentOverlay(const GuiPanelBounds &clipBounds,
                                               const glm::dmat4 &viewProjection) const {
  const auto &state = componentAlignmentState_;
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || !componentAlignmentVisible_ ||
      !state.active || clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f ||
      (componentAlignmentRequest_ && componentAlignmentRequest_->command == ComponentAlignmentCommand::Cancel))
    return;
  auto *viewport = ImGui::GetMainViewport();
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  const glm::dvec2 viewportSize(viewport->Size.x, viewport->Size.y);
  const ImVec2 min{clipBounds.position.x, clipBounds.position.y};
  const ImVec2 max{min.x + clipBounds.size.x, min.y + clipBounds.size.y};
  const ImRect bounds(min, max);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto screen = [&](const renderer::MeasurementProjectedPoint &point) {
    return ImVec2{viewport->Pos.x + static_cast<float>(point.screenPixels.x),
                  viewport->Pos.y + static_cast<float>(point.screenPixels.y)};
  };
  const auto stroke = [&](glm::dvec3 from, glm::dvec3 to, ImU32 color, float width) {
    if (const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportSize, from, to)) {
      const auto a = screen((*segment)[0]);
      const auto b = screen((*segment)[1]);
      draw->AddLine(a, b, kOverlayBackground, (width + 1.5f) * dpi);
      draw->AddLine(a, b, color, width * dpi);
    }
  };
  const auto marker = [&](glm::dvec3 world, const char *label, ImU32 color, float labelOffset) {
    const auto projected = renderer::ProjectMeasurementPoint(viewProjection, viewportSize, world);
    if (!projected)
      return;
    const auto point = screen(*projected);
    draw->AddCircleFilled(point, 5.5f * dpi, kOverlayBackground);
    draw->AddCircleFilled(point, 3.2f * dpi, color);
    const auto extent = ImGui::CalcTextSize(label);
    const float width = std::min(extent.x, clipBounds.size.x - 12.0f * dpi);
    if (!bounds.Contains(point) || width <= 0.0f || extent.y + 8.0f * dpi > clipBounds.size.y)
      return;
    const float x = std::max(min.x + 6.0f * dpi, std::min(point.x + 7.0f * dpi, max.x - width - 6.0f * dpi));
    const float y = std::max(min.y + 4.0f * dpi,
                             std::min(point.y + labelOffset * dpi, max.y - extent.y - 4.0f * dpi));
    draw->AddRectFilled({x - 4.0f * dpi, y - 2.0f * dpi}, {x + width + 4.0f * dpi, y + extent.y + 2.0f * dpi},
                        kOverlayBackground, 3.0f * dpi);
    ImGui::RenderTextEllipsis(draw, {x, y}, {x + width, y + extent.y}, x + width, label, nullptr, &extent);
  };
  const auto witness = [&](const std::optional<ComponentAlignmentWitness> &reference, ImU32 color,
                           const char *label, float labelOffset) {
    if (!reference)
      return;
    if (reference->worldEdge) {
      const auto &edge = *reference->worldEdge;
      stroke(edge[0], edge[1], color, 2.1f);
    }
    if (reference->worldFace) {
      const auto &face = *reference->worldFace;
      for (size_t i = 0; i < face.size(); ++i)
        stroke(face[i], face[(i + 1) % face.size()], color, 1.7f);
    }
    marker(reference->worldPosition, label, color, labelOffset);
  };

  draw->PushClipRect(min, max, true);
  const bool updating = componentAlignmentRequest_ && componentAlignmentRequest_->command == ComponentAlignmentCommand::Options;
  if (!updating && !componentAlignmentOwnsViewport() && state.preview) {
    for (const auto &edge : state.preview->previewEdges)
      stroke(edge[0], edge[1], kPreviewColor, 1.2f);
    if (state.preview->targetWorldPosition) {
      if (state.moving)
        stroke(state.moving->worldPosition, *state.preview->targetWorldPosition, kPreviewColor, 1.6f);
      marker(*state.preview->targetWorldPosition, "Preview", kPreviewColor, 5.0f);
    }
  }
  witness(state.moving, kMovingColor, "Moving", -22.0f);
  witness(state.fixed, kFixedColor, "Fixed", 28.0f);
  draw->PopClipRect();
}

}  // namespace container::ui

#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

namespace container::ui {
namespace {

using renderer::BimModelCompareChangeKind;

constexpr ImU32 kBeforeGeometry = IM_COL32(255, 197, 111, 255);
constexpr ImU32 kAfterGeometry = IM_COL32(87, 221, 242, 255);

const char *RevisionFindingLabel(BimModelCompareChangeKind kind) {
  switch (kind) {
    case BimModelCompareChangeKind::Added: return "Added";
    case BimModelCompareChangeKind::Removed: return "Removed";
    case BimModelCompareChangeKind::ChangedType: return "Type changed";
    case BimModelCompareChangeKind::ChangedStorey: return "Storey changed";
    case BimModelCompareChangeKind::ChangedMaterial: return "Material changed";
    case BimModelCompareChangeKind::ChangedBounds: return "Bounds changed";
    case BimModelCompareChangeKind::ChangedPlacement: return "Placement changed";
    case BimModelCompareChangeKind::ChangedShape: return "Shape changed";
    case BimModelCompareChangeKind::ChangedProperty: return "Property changed";
    case BimModelCompareChangeKind::AmbiguousIdentity: return "Ambiguous identity";
    case BimModelCompareChangeKind::PlacementUnavailable: return "Placement unavailable";
    case BimModelCompareChangeKind::ShapeUnavailable: return "Shape unavailable";
  }
  return "Finding";
}

const char *RevisionDisplayLabel(BimRevisionDisplay display) {
  switch (display) {
    case BimRevisionDisplay::Before: return "Before";
    case BimRevisionDisplay::After: return "After";
    case BimRevisionDisplay::Both: return "Both";
  }
  return "Both";
}

const std::string &RevisionOccurrenceLabel(const BimRevisionCompareUiRow &row) {
  return row.displayName.empty() ? row.change.identity : row.displayName;
}

} // namespace

void GuiManager::setBimRevisionCompareUiState(BimRevisionCompareUiState state) {
  bimRevisionCompareUiState_ = std::move(state);
}

BimRevisionCompareUiRequests GuiManager::consumeBimRevisionCompareUiRequests() {
  return std::exchange(bimRevisionCompareUiRequests_, {});
}

void GuiManager::drawBimRevisionComparePanel() {
  if (!ImGui::TreeNode("Model Compare")) return;

  const auto &state = bimRevisionCompareUiState_;
  auto &requests = bimRevisionCompareUiRequests_;
  const auto &style = ImGui::GetStyle();
  const float available = ImGui::GetContentRegionAvail().x;
  const float right = ImGui::GetCursorScreenPos().x + available;
  const auto sameLineIfFits = [&](const char *label) {
    const float buttonWidth = ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + buttonWidth <= right)
      ImGui::SameLine();
  };

  ImGui::TextDisabled("Baseline IFC");
  ImGui::TextWrapped("%s", state.baselinePath.empty() ? "No baseline captured" : state.baselinePath.c_str());
  ImGui::BeginDisabled(!state.canCaptureBaseline || state.running);
  if (ImGui::Button("Capture baseline")) {
    requests.captureBaseline = true;
    bimRevisionPickerError_.clear();
  }
  ImGui::EndDisabled();
  ImGui::SetItemTooltip("Capture the current IFC model as the baseline.");

  ImGui::TextDisabled("Revised IFC");
  ImGui::TextWrapped("%s", state.revisedPath.empty() ? "No revised IFC loaded" : state.revisedPath.c_str());
  ImGui::BeginDisabled(state.baselinePath.empty() || state.running);
  if (ImGui::Button("Load revised IFC...")) {
    auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
    try {
      if (const auto path = PickNativeModelPath(owner, NativeModelPickerMode::OpenModel)) {
        auto extension = util::pathToUtf8(path->extension());
        std::ranges::transform(extension, extension.begin(), [](char ch) {
          return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch;
        });
        if (extension == ".ifc") {
          requests.loadRevisedPath = util::pathToUtf8(*path);
          bimRevisionPickerError_.clear();
        } else {
          bimRevisionPickerError_ = "Choose an IFC (.ifc) model.";
        }
      }
    } catch (const std::exception &error) {
      bimRevisionPickerError_ = error.what();
    }
  }
  ImGui::EndDisabled();
  if (!bimRevisionPickerError_.empty()) ImGui::TextWrapped("%s", bimRevisionPickerError_.c_str());

  ImGui::SeparatorText("Comparison settings");
  ImGui::BeginDisabled(state.running);
  ImGui::TextUnformatted("Length tolerance (mm)");
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputDouble("##RevisionToleranceMm", &bimRevisionToleranceMm_, 0.0, 0.0, "%.6g");
  ImGui::SetItemTooltip("Supported range 0.001 to 1000 mm.");
  ImGui::SetNextItemWidth(-1.0f);
  ImGui::InputTextWithHint("##RevisionPropertySet", "All named property sets", &bimRevisionPropertySet_);
  ImGui::SetItemTooltip("Enter an exact property set name, or leave blank to compare all named sets.");
  const double toleranceMeters = bimRevisionToleranceMm_ / 1000.0;
  const bool validTolerance = std::isfinite(bimRevisionToleranceMm_) &&
      bimRevisionToleranceMm_ >= 0.001 && bimRevisionToleranceMm_ <= 1000.0;
  if (!validTolerance) ImGui::TextWrapped("Enter a tolerance from 0.001 to 1000 mm.");
  ImGui::BeginDisabled(!state.canCompare || !validTolerance);
  if (ImGui::Button("Compare")) requests.compare = BimRevisionCompareStart{toleranceMeters, bimRevisionPropertySet_};
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (state.running) {
    sameLineIfFits("Cancel");
    if (ImGui::Button("Cancel")) requests.cancel = true;
  } else if (!state.baselinePath.empty() || !state.revisedPath.empty() || state.reportReady) {
    sameLineIfFits("Clear comparison");
    if (ImGui::Button("Clear comparison")) {
      requests.clear = true;
      bimRevisionPickerError_.clear();
    }
  }
  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.49f, 1.0f));
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError) ImGui::PopStyleColor();
  }
  if (!state.reportReady || state.running) {
    ImGui::TreePop();
    return;
  }

  ImGui::SeparatorText("Findings");
  if (state.rows.empty()) {
    ImGui::TextDisabled("No detected changes");
  } else {
    ImGui::TextDisabled("%zu %s", state.rows.size(), state.rows.size() == 1 ? "finding" : "findings");
    const bool separateColumns = available >= ImGui::GetFontSize() * 24.0f;
    const float tableHeight = ImGui::GetTextLineHeightWithSpacing() *
        static_cast<float>(std::min(state.rows.size() + 1, size_t{8})) + style.CellPadding.y * 2.0f;
    if (ImGui::BeginTable("##RevisionFindings", separateColumns ? 2 : 1,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                          ImGuiTableFlags_ScrollY | ImGuiTableFlags_NoSavedSettings, {0.0f, tableHeight})) {
      ImGui::TableSetupColumn("Finding", separateColumns ? ImGuiTableColumnFlags_WidthFixed : ImGuiTableColumnFlags_WidthStretch,
                              separateColumns ? ImGui::GetFontSize() * 11.5f : 0.0f);
      if (separateColumns) ImGui::TableSetupColumn("Element", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(state.rows.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const auto rowIndex = static_cast<size_t>(index);
          const auto &row = state.rows[rowIndex];
          const auto *kind = RevisionFindingLabel(row.change.kind);
          const auto &name = RevisionOccurrenceLabel(row);
          const std::string note = separateColumns || name.empty() ? kind : std::string(kind) + "  |  " + name;
          ImGui::PushID(index);
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          const auto position = ImGui::GetCursorScreenPos();
          const float width = ImGui::GetContentRegionAvail().x;
          if (ImGui::Selectable("##RevisionFinding", state.selectedRow == rowIndex, ImGuiSelectableFlags_SpanAllColumns))
            requests.selectRow = rowIndex;
          ImGui::SetItemTooltip("%s  |  %s", kind, row.change.identity.c_str());
          auto *draw = ImGui::GetWindowDrawList();
          draw->PushClipRect(position, {position.x + width, position.y + ImGui::GetTextLineHeight()}, true);
          const ImU32 color = row.change.kind == BimModelCompareChangeKind::AmbiguousIdentity
              ? kBeforeGeometry : ImGui::GetColorU32(ImGuiCol_Text);
          draw->AddText(position, color, note.c_str());
          draw->PopClipRect();
          if (separateColumns) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(name.c_str());
            ImGui::SetItemTooltip("%s", name.c_str());
          }
          ImGui::PopID();
        }
      }
      ImGui::EndTable();
    }
  }

  if (state.selectedRow && *state.selectedRow < state.rows.size()) {
    const auto &row = state.rows[*state.selectedRow];
    const auto &change = row.change;
    ImGui::SeparatorText(RevisionFindingLabel(change.kind));
    if (!row.displayName.empty()) ImGui::TextWrapped("%s", row.displayName.c_str());
    if (!change.identity.empty() && change.identity != row.displayName)
      ImGui::TextWrapped("%s", change.identity.c_str());
    if (!change.propertyName.empty())
      ImGui::TextWrapped("%s / %s", change.propertySet.c_str(), change.propertyName.c_str());
    if (!change.beforeValue.empty() || !change.afterValue.empty() || change.kind == BimModelCompareChangeKind::ChangedProperty) {
      ImGui::TextDisabled("Before value");
      ImGui::TextWrapped("%s", change.beforeValue.empty() ? "(empty)" : change.beforeValue.c_str());
      ImGui::TextDisabled("After value");
      ImGui::TextWrapped("%s", change.afterValue.empty() ? "(empty)" : change.afterValue.c_str());
    }

    if (change.kind == BimModelCompareChangeKind::AmbiguousIdentity) {
      ImGui::TextWrapped("This element has no unique IFC GlobalId. Select a unique finding to inspect its geometry.");
    } else if (!row.beforeGeometry && !row.afterGeometry) {
      ImGui::TextWrapped("No review geometry is available for this finding.");
      ImGui::SetItemTooltip("Preview requires supported tessellated geometry within the review limits.");
    } else {
      ImGui::TextUnformatted("Viewport overlay");
      ImGui::SetNextItemWidth(-1.0f);
      if (ImGui::BeginCombo("##RevisionDisplay", RevisionDisplayLabel(state.display))) {
        for (const auto display : {BimRevisionDisplay::Before, BimRevisionDisplay::After, BimRevisionDisplay::Both}) {
          if (ImGui::Selectable(RevisionDisplayLabel(display), state.display == display)) requests.display = display;
          if (state.display == display) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
      }
      if (state.display != BimRevisionDisplay::After) {
        if (row.beforeGeometry) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kBeforeGeometry), "Before");
        else {
          ImGui::TextDisabled("Before unavailable");
          ImGui::SetItemTooltip("Preview requires supported tessellated geometry within the review limits.");
        }
      }
      if (state.display != BimRevisionDisplay::Before) {
        if (row.afterGeometry) ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(kAfterGeometry), "After");
        else {
          ImGui::TextDisabled("After unavailable");
          ImGui::SetItemTooltip("Preview requires supported tessellated geometry within the review limits.");
        }
      }
      bool isolate = state.isolated;
      if (ImGui::Checkbox("Isolate finding", &isolate)) requests.isolate = isolate;
      sameLineIfFits("Frame finding");
      if (ImGui::Button("Frame finding")) requests.frameRow = state.selectedRow;
      sameLineIfFits("Close overlay");
      if (ImGui::Button("Close overlay")) requests.selectRow = state.selectedRow;
    }
  }

  ImGui::SeparatorText("Report");
  ImGui::SetNextItemWidth(-1.0f);
  const bool enter = ImGui::InputTextWithHint("##RevisionReportPath", "JSON report path", &bimRevisionExportPath_,
                                           ImGuiInputTextFlags_EnterReturnsTrue);
  const bool hasExportPath = bimRevisionExportPath_.find_first_not_of(" \t\r\n") != std::string::npos;
  ImGui::BeginDisabled(!hasExportPath);
  const bool exportClicked = ImGui::Button("Export JSON");
  ImGui::EndDisabled();
  if (hasExportPath && (enter || exportClicked)) requests.exportPath = bimRevisionExportPath_;
  ImGui::TreePop();
}

void GuiManager::drawBimRevisionCompareOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection,
                                                std::span<const std::array<glm::dvec3, 2>> before,
                                                std::span<const std::array<glm::dvec3, 2>> after) const {
  if (!editorOverlaysEnabled() || (before.empty() && after.empty()) ||
      !(clipBounds.size.x > 0.0f && clipBounds.size.y > 0.0f))
    return;

  auto *viewport = ImGui::GetMainViewport();
  const glm::dvec2 viewportSize(viewport->Size.x, viewport->Size.y);
  const auto screen = [&](glm::dvec2 point) {
    return ImVec2(viewport->Pos.x + static_cast<float>(point.x), viewport->Pos.y + static_cast<float>(point.y));
  };
  const ImVec2 clipMin(clipBounds.position.x, clipBounds.position.y);
  const ImVec2 clipMax(clipMin.x + clipBounds.size.x, clipMin.y + clipBounds.size.y);
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr ImU32 outline = IM_COL32(12, 19, 29, 235);
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect(clipMin, clipMax, true);
  const auto drawEdges = [&](std::span<const std::array<glm::dvec3, 2>> edges, ImU32 color,
                             float width, bool drawOutline) {
    for (const auto &edge : edges) {
      const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportSize, edge[0], edge[1]);
      if (!segment) continue;
      const auto a = screen((*segment)[0].screenPixels), b = screen((*segment)[1].screenPixels);
      if ((a.x == b.x && a.y == b.y) || std::max(a.x, b.x) < clipMin.x || std::min(a.x, b.x) > clipMax.x ||
          std::max(a.y, b.y) < clipMin.y || std::min(a.y, b.y) > clipMax.y)
        continue;
      if (drawOutline) draw->AddLine(a, b, outline, (width + 1.5f) * dpi);
      draw->AddLine(a, b, color, width * dpi);
    }
  };
  const auto display = bimRevisionCompareUiState_.display;
  const bool both = display == BimRevisionDisplay::Both && !before.empty() && !after.empty();
  if (display != BimRevisionDisplay::After) drawEdges(before, kBeforeGeometry, both ? 3.5f : 2.2f, true);
  if (display != BimRevisionDisplay::Before) drawEdges(after, kAfterGeometry, both ? 1.5f : 2.2f, !both);
  draw->PopClipRect();
}

} // namespace container::ui

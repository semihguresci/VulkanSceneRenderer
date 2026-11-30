#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::ui {
namespace {

constexpr char kAssemblyPartsWindow[] = "Assembly parts";
constexpr char kAssemblyPartsExport[] = "Export assembly parts";
constexpr char kAssemblyPartsRestart[] = "Restart item numbering";

void PartsSameLineIfFits(const char *label) {
  const auto &style = ImGui::GetStyle();
  const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
  const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
  if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right)
    ImGui::SameLine();
}

bool ValidPartsBounds(const AssemblyPartsOverlayOccurrence &occurrence) {
  for (int axis = 0; axis < 3; ++axis) {
    const auto lo = occurrence.worldBoundsMin[axis], hi = occurrence.worldBoundsMax[axis];
    if (!std::isfinite(lo) || !std::isfinite(hi) || lo > hi)
      return false;
  }
  return true;
}

glm::dvec3 PartBoundsCorner(const AssemblyPartsOverlayOccurrence &occurrence, const unsigned index) {
  const auto lo = occurrence.worldBoundsMin, hi = occurrence.worldBoundsMax;
  return {index & 1u ? hi.x : lo.x, index & 2u ? hi.y : lo.y, index & 4u ? hi.z : lo.z};
}

}  // namespace

void GuiManager::setAssemblyPartsUiState(AssemblyPartsUiState state) {
  const auto &previous = assemblyPartsUiState_;
  const bool newDocument = previous.documentGeneration != state.documentGeneration;
  if (newDocument) {
    assemblyPartsRequest_.reset();
    assemblyPartsModal_.reset();
    assemblyPartsOpenModal_ = false;
  }
  if (newDocument || previous.selectedRowKey != state.selectedRowKey || !state.canMapSelected)
    assemblyPartsMappingId_.clear();
  if (newDocument || previous.selectedRowKey != state.selectedRowKey || previous.selectedBranchScope != state.selectedBranchScope)
    assemblyPartsRevealSelection_ = true;
  assemblyPartsUiState_ = std::move(state);
}

void GuiManager::queueAssemblyPartsRequest(AssemblyPartsRequest request) {
  request.documentGeneration = assemblyPartsUiState_.documentGeneration;
  assemblyPartsRequest_ = std::move(request);
}

void GuiManager::openAssemblyParts() {
  assemblyPartsVisible_ = true;
  assemblyPartsFocus_ = true;
  assemblyPartsRevealSelection_ = true;
}

bool GuiManager::drawAssemblyPartsRow(const AssemblyPartsRowUi &row, const std::optional<std::string> &scope,
                                      uint32_t depth, bool branch, bool reveal) {
  const auto &state = assemblyPartsUiState_;
  const bool matchesScope = !assemblyPartsHierarchical_ || !state.selectedBranchScope || scope == state.selectedBranchScope;
  const bool selected = matchesScope && row.key == state.selectedRowKey && (!branch || state.selectedBranchScope);
  ImGui::PushID(scope ? scope->c_str() : "FlatAssemblyPartsRow");
  ImGui::PushID(static_cast<int>(ImHashData(row.key.data(), row.key.size())));

  ImGui::TableNextRow();
  ImGui::TableSetColumnIndex(0);
  if (row.itemNumber && *row.itemNumber != 0)
    ImGui::Text("%u", *row.itemNumber);
  else
    ImGui::TextDisabled("—");

  ImGui::TableSetColumnIndex(1);
  const float indent = std::min(static_cast<float>(depth) * ImGui::GetStyle().IndentSpacing,
                                ImGui::GetContentRegionAvail().x * 0.33f);
  if (indent > 0.0f)
    ImGui::Indent(indent);
  const std::string label = (row.name.empty() ? "Unnamed part" : row.name) + std::string("###AssemblyPartsRow");
  bool expanded = true;
  bool activated = false;
  if (branch) {
    if (reveal)
      ImGui::SetNextItemOpen(true);
    auto flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_NoTreePushOnOpen | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (depth == 0)
      flags |= ImGuiTreeNodeFlags_DefaultOpen;
    if (selected)
      flags |= ImGuiTreeNodeFlags_Selected;
    expanded = ImGui::TreeNodeEx(label.c_str(), flags);
    activated = ImGui::IsItemClicked() || ImGui::IsItemActivated();
  } else {
    activated = ImGui::Selectable(label.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns);
  }
  if (activated && !state.busy && !assemblyPartsRequest_)
    queueAssemblyPartsRequest({.command = AssemblyPartsCommand::SelectRow, .rowKey = row.key, .branchScope = scope});
  if (reveal && selected)
    ImGui::SetScrollHereY();
  if (!row.name.empty())
    ImGui::SetItemTooltip("%s", row.name.c_str());
  if (!row.partId.empty()) {
    ImGui::TextWrapped("ID %s", row.partId.c_str());
  } else if (!branch && row.unresolved != 0) {
    ImGui::TextWrapped("Unresolved identity");
  } else if (branch && row.unresolved != 0) {
    ImGui::TextDisabled("%u unresolved", row.unresolved);
  }
  if (indent > 0.0f)
    ImGui::Unindent(indent);

  ImGui::TableSetColumnIndex(2);
  ImGui::Text("%u / %u", row.visible, row.total);
  ImGui::SetItemTooltip("%u visible / %u total", row.visible, row.total);
  ImGui::PopID();
  ImGui::PopID();
  return expanded;
}

void GuiManager::drawAssemblyPartsTable() {
  const auto &state = assemblyPartsUiState_;
  const bool hierarchy = assemblyPartsHierarchical_;
  if ((hierarchy && state.hierarchyRows.empty()) || (!hierarchy && state.flatRows.empty())) {
    ImGui::TextWrapped("Load a glTF assembly to list its parts.");
    return;
  }
  if (!hierarchy)
    ImGui::Combo("Sort by", &assemblyPartsSort_, "Item number\0Part name\0Part ID\0");
  constexpr auto flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;
  if (!ImGui::BeginTable("AssemblyPartsRows", 3, flags))
    return;
  const bool wide = ImGui::GetContentRegionAvail().x >= 330.0f * ImGui::GetStyle().FontScaleDpi;
  ImGui::TableSetupColumn("Item", ImGuiTableColumnFlags_WidthFixed);
  ImGui::TableSetupColumn(hierarchy ? "Part or branch" : "Part", ImGuiTableColumnFlags_WidthStretch);
  const char *countLabel = wide ? "Visible / total" : "Count";
  ImGui::TableSetupColumn(countLabel, ImGuiTableColumnFlags_WidthFixed,
                         std::max(ImGui::CalcTextSize(countLabel).x, ImGui::CalcTextSize("00 / 000").x));
  ImGui::TableHeadersRow();
  const bool reveal = std::exchange(assemblyPartsRevealSelection_, false);
  if (hierarchy) {
    // The renderer supplies preorder rows. Reopening the selected path also
    // makes a picked occurrence discoverable inside previously folded branches.
    std::vector<size_t> revealPath;
    if (reveal && (!state.selectedRowKey.empty() || state.selectedBranchScope)) {
      for (size_t index = 0; index < state.hierarchyRows.size(); ++index) {
        const auto &entry = state.hierarchyRows[index];
        while (!revealPath.empty() && state.hierarchyRows[revealPath.back()].depth >= entry.depth)
          revealPath.pop_back();
        if (entry.row.key == state.selectedRowKey && (!state.selectedBranchScope || entry.branchScope == state.selectedBranchScope)) {
          revealPath.push_back(index);
          break;
        }
        if (entry.branch)
          revealPath.push_back(index);
        if (index + 1 == state.hierarchyRows.size())
          revealPath.clear();
      }
    }
    std::optional<uint32_t> foldedDepth;
    for (size_t index = 0; index < state.hierarchyRows.size(); ++index) {
      const auto &entry = state.hierarchyRows[index];
      if (foldedDepth && entry.depth > *foldedDepth)
        continue;
      foldedDepth.reset();
      if (!drawAssemblyPartsRow(entry.row, entry.branchScope, entry.depth, entry.branch, std::ranges::contains(revealPath, index)))
        foldedDepth = entry.depth;
    }
  } else {
    std::vector<const AssemblyPartsRowUi *> ordered;
    ordered.reserve(state.flatRows.size());
    for (const auto &row : state.flatRows)
      ordered.push_back(&row);
    const auto sort = assemblyPartsSort_;
    std::ranges::sort(ordered, [sort](const auto *left, const auto *right) {
      const auto missing = std::numeric_limits<uint32_t>::max();
      const auto leftNumber = left->itemNumber.value_or(missing), rightNumber = right->itemNumber.value_or(missing);
      if (sort == 0 && leftNumber != rightNumber)
        return leftNumber < rightNumber;
      if (sort == 1 && left->name != right->name)
        return left->name < right->name;
      if (sort == 2 && left->partId != right->partId)
        return left->partId < right->partId;
      return left->key < right->key;
    });
    for (const auto *row : ordered)
      drawAssemblyPartsRow(*row, std::nullopt, 0, false, reveal && row->key == state.selectedRowKey);
  }
  ImGui::EndTable();
}

void GuiManager::drawAssemblyPartsExportDialog() {
  using Command = AssemblyPartsCommand;
  const float width = std::min(420.0f * ImGui::GetStyle().FontScaleDpi, ImGui::GetMainViewport()->WorkSize.x * 0.9f);
  ImGui::SetNextWindowSize({width, 0.0f}, ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(kAssemblyPartsExport, nullptr, ImGuiWindowFlags_AlwaysAutoResize))
    return;
  if (assemblyPartsModal_ != Command::ExportCsv) {
    ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
    return;
  }

  ImGui::TextUnformatted("CSV destination");
  if (ImGui::IsWindowAppearing())
    ImGui::SetKeyboardFocusHere();
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::InputText("##AssemblyPartsCsvPath", &assemblyPartsExportPath_)) {
    assemblyPartsExportError_.clear();
    assemblyPartsReplaceExport_ = false;
  }
  if (ImGui::Button("Browse…")) {
    try {
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      if (const auto path = PickNativeAssemblyPartsCsvPath(owner)) {
        assemblyPartsExportPath_ = util::pathToUtf8(*path);
        assemblyPartsExportError_.clear();
        assemblyPartsReplaceExport_ = false;
      }
    } catch (const std::exception &error) {
      assemblyPartsExportError_ = error.what();
    }
  }
  ImGui::Checkbox("Replace existing CSV", &assemblyPartsReplaceExport_);

  bool close = false;
  ImGui::BeginDisabled(!assemblyPartsUiState_.canExport || assemblyPartsUiState_.busy || assemblyPartsRequest_ ||
                       assemblyPartsExportPath_.empty());
  if (ImGui::Button("Export CSV")) {
    try {
      auto path = util::pathFromUtf8(assemblyPartsExportPath_);
      if (path.extension().empty())
        path += ".csv";
      auto extension = util::pathToUtf8(path.extension());
      for (auto &ch : extension) {
        if (ch >= 'A' && ch <= 'Z')
          ch = static_cast<char>(ch - 'A' + 'a');
      }
      if (extension != ".csv")
        throw std::invalid_argument("Enter a .csv destination.");
      queueAssemblyPartsRequest({.command = Command::ExportCsv, .path = util::pathToUtf8(path),
                                 .replaceExisting = assemblyPartsReplaceExport_});
      close = true;
    } catch (const std::exception &error) {
      assemblyPartsExportError_ = error.what();
    }
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Cancel") || close || (!ImGui::IsAnyItemActive() && ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
    assemblyPartsModal_.reset();
    ImGui::CloseCurrentPopup();
  } else if (!assemblyPartsExportError_.empty()) {
    ImGui::TextWrapped("%s", assemblyPartsExportError_.c_str());
  }
  ImGui::EndPopup();
}

void GuiManager::drawAssemblyParts(const GuiPanelBounds &workArea) {
  if (!initialized_ || !imguiFrameOpen_ || !assemblyPartsVisible_)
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
    const auto size = glm::min(glm::vec2(450.0f, 660.0f) * dpi, glm::max(workArea.size - 2.0f * offset, glm::vec2(1.0f)));
    ImGui::SetNextWindowPos({workArea.position.x + offset.x, workArea.position.y + offset.y}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({size.x, size.y}, ImGuiCond_FirstUseEver);
  }
  if (std::exchange(assemblyPartsFocus_, false)) {
    ImGui::SetNextWindowCollapsed(false);
    ImGui::SetNextWindowFocus();
  }
  if (!ImGui::Begin(kAssemblyPartsWindow, &assemblyPartsVisible_)) {
    ImGui::End();
    return;
  }

  using Command = AssemblyPartsCommand;
  const auto &state = assemblyPartsUiState_;
  const bool unavailable = state.busy || assemblyPartsRequest_.has_value();
  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError)
      ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.60f, 0.54f, 1.0f));
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError)
      ImGui::PopStyleColor();
  }

  int mode = assemblyPartsHierarchical_ ? 1 : 0;
  ImGui::SetNextItemWidth(-FLT_MIN);
  if (ImGui::Combo("##AssemblyPartsMode", &mode, "Flat list\0Assembly hierarchy\0")) {
    assemblyPartsHierarchical_ = mode == 1;
    assemblyPartsRevealSelection_ = true;
  }
  bool callouts = state.showCallouts;
  ImGui::BeginDisabled(unavailable);
  if (ImGui::Checkbox("Show callouts", &callouts))
    queueAssemblyPartsRequest({.command = Command::SetCallouts, .showCallouts = callouts});
  ImGui::EndDisabled();
  PartsSameLineIfFits("Export CSV…");
  ImGui::BeginDisabled(!state.canExport || unavailable || assemblyPartsRequest_);
  if (ImGui::Button("Export CSV…")) {
    assemblyPartsModal_ = Command::ExportCsv;
    assemblyPartsOpenModal_ = true;
    assemblyPartsExportPath_ = "assembly-parts.csv";
    assemblyPartsExportError_.clear();
    assemblyPartsReplaceExport_ = false;
  }
  ImGui::EndDisabled();

  if (state.numberingNeedsRestart) {
    if (state.diagnostic.empty())
      ImGui::TextWrapped("The source revision needs a new item numbering assignment.");
    ImGui::BeginDisabled(unavailable || assemblyPartsRequest_);
    if (ImGui::Button("Restart numbering…")) {
      assemblyPartsModal_ = Command::RestartNumbering;
      assemblyPartsOpenModal_ = true;
    }
    ImGui::EndDisabled();
  }
  if (!state.selectedOccurrenceLabel.empty())
    ImGui::TextWrapped("Selected  %s", state.selectedOccurrenceLabel.c_str());
  if (!state.selectionDiagnostic.empty())
    ImGui::TextWrapped("%s", state.selectionDiagnostic.c_str());
  if (state.canMapSelected) {
    ImGui::TextUnformatted("Part ID for the selected mesh");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputText("##AssemblyPartMappingId", &assemblyPartsMappingId_);
    const auto &id = assemblyPartsMappingId_;
    const bool validId = id.find_first_not_of(' ') != std::string::npos && id.size() <= util::kMaxReviewAssemblyPartIdBytes &&
        std::ranges::none_of(id, [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; });
    if (!id.empty() && !validId)
      ImGui::TextWrapped("Enter a part ID of up to %zu UTF-8 bytes without control characters.", util::kMaxReviewAssemblyPartIdBytes);
    ImGui::BeginDisabled(!validId || unavailable || assemblyPartsRequest_);
    if (ImGui::Button("Map selected mesh"))
      queueAssemblyPartsRequest({.command = Command::MapSelected, .partId = id});
    ImGui::EndDisabled();
  }
  if (!state.flatRows.empty())
    ImGui::TextWrapped("Visible / total occurrences. Totals include hidden parts. Branch totals include descendants.");
  drawAssemblyPartsTable();

  if (std::exchange(assemblyPartsOpenModal_, false))
    ImGui::OpenPopup(assemblyPartsModal_ == Command::ExportCsv ? kAssemblyPartsExport : kAssemblyPartsRestart);
  drawAssemblyPartsExportDialog();
  ImGui::SetNextWindowSize({std::min(385.0f * dpi, ImGui::GetMainViewport()->WorkSize.x * 0.9f), 0.0f}, ImGuiCond_Appearing);
  if (ImGui::BeginPopupModal(kAssemblyPartsRestart, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    if (assemblyPartsModal_ != Command::RestartNumbering) {
      ImGui::CloseCurrentPopup();
    } else {
      ImGui::TextWrapped("Restart item numbering for the current source revision? This replaces its previous assignments.");
      ImGui::BeginDisabled(unavailable || !state.numberingNeedsRestart || assemblyPartsRequest_);
      const bool confirm = ImGui::Button("Restart numbering");
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (ImGui::Button("Cancel") || confirm || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        if (confirm)
          queueAssemblyPartsRequest({.command = Command::RestartNumbering});
        assemblyPartsModal_.reset();
        ImGui::CloseCurrentPopup();
      }
    }
    ImGui::EndPopup();
  }
  ImGui::End();
}

void GuiManager::drawAssemblyPartsOverlay(const GuiPanelBounds &clipBounds, const glm::dmat4 &viewProjection,
                                        std::span<const AssemblyPartsOverlayOccurrence> occurrences) const {
  if (!initialized_ || !imguiFrameOpen_ || !editorOverlaysEnabled() || occurrences.empty() ||
      clipBounds.size.x <= 0.0f || clipBounds.size.y <= 0.0f)
    return;
  auto *viewport = ImGui::GetMainViewport();
  auto *draw = ImGui::GetBackgroundDrawList(viewport);
  const glm::dvec2 viewportPixels(viewport->Size.x, viewport->Size.y);
  const auto origin = clipBounds.position;
  const auto extent = origin + clipBounds.size;
  const ImRect clip({origin.x, origin.y}, {extent.x, extent.y});
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  constexpr ImU32 accent = IM_COL32(112, 216, 240, 215);
  constexpr ImU32 outline = IM_COL32(12, 18, 27, 224);
  constexpr ImU32 neutral = IM_COL32(218, 229, 237, 235);

  const auto screen = [&](const renderer::MeasurementProjectedPoint &projected) {
    return ImVec2{viewport->Pos.x + static_cast<float>(projected.screenPixels.x),
                  viewport->Pos.y + static_cast<float>(projected.screenPixels.y)};
  };
  const auto projectAnchor = [&](glm::dvec3 world) -> std::optional<ImVec2> {
    if (const auto projected = renderer::ProjectMeasurementPoint(viewProjection, viewportPixels, world)) {
      const auto point = screen(*projected);
      if (clip.Contains(point))
        return point;
    }
    return std::nullopt;
  };

  draw->PushClipRect(clip.Min, clip.Max, true);
  for (const auto &occurrence : occurrences) {
    if (!occurrence.highlighted || !ValidPartsBounds(occurrence))
      continue;
    for (unsigned corner = 0; corner < 8; ++corner) {
      for (const unsigned axis : {1u, 2u, 4u}) {
        if (corner & axis)
          continue;
        const auto segment = renderer::ProjectMeasurementSegment(viewProjection, viewportPixels,
            PartBoundsCorner(occurrence, corner), PartBoundsCorner(occurrence, corner | axis));
        if (segment) {
          const auto a = screen((*segment)[0]), b = screen((*segment)[1]);
          draw->AddLine(a, b, outline, 2.6f * dpi);
          draw->AddLine(a, b, accent, 1.25f * dpi);
        }
      }
    }
  }

  if (assemblyPartsUiState_.showCallouts) {
    std::vector<ImRect> occupied;
    const auto callout = [&](const AssemblyPartsOverlayOccurrence &occurrence) {
      if (!occurrence.itemNumber || *occurrence.itemNumber == 0 || !ValidPartsBounds(occurrence))
        return;
      auto center = occurrence.worldBoundsMin * 0.5 + occurrence.worldBoundsMax * 0.5;
      center.y = occurrence.worldBoundsMax.y;
      auto anchor = projectAnchor(center);
      for (unsigned corner = 0; !anchor && corner < 8; ++corner)
        anchor = projectAnchor(PartBoundsCorner(occurrence, corner));
      if (!anchor)
        return;

      const auto label = std::to_string(*occurrence.itemNumber);
      const auto textSize = ImGui::CalcTextSize(label.c_str());
      const float width = textSize.x + 12.0f * dpi;
      const float height = textSize.y + 6.0f * dpi;
      const float margin = 3.0f * dpi;
      const float minX = clip.Min.x + margin, maxX = clip.Max.x - width - margin;
      const float minY = clip.Min.y + margin, maxY = clip.Max.y - height - margin;
      if (minX > maxX || minY > maxY)
        return;
      const float gap = 10.0f * dpi;
      const std::array<ImVec2, 6> offsets{{{gap, -height - gap}, {gap, gap}, {-width - gap, -height - gap},
                                    {-width - gap, gap}, {-width * 0.5f, -height - 2.0f * gap}, {-width * 0.5f, 2.0f * gap}}};
      for (const auto &offset : offsets) {
        const ImVec2 corner{std::clamp(anchor->x + offset.x, minX, maxX), std::clamp(anchor->y + offset.y, minY, maxY)};
        const ImRect bubble(corner, {corner.x + width, corner.y + height});
        ImRect clearance = bubble;
        clearance.Expand(margin);
        if (std::ranges::any_of(occupied, [&](const auto &other) { return clearance.Overlaps(other); }))
          continue;
        const ImVec2 tip{std::clamp(anchor->x, bubble.Min.x, bubble.Max.x), std::clamp(anchor->y, bubble.Min.y, bubble.Max.y)};
        const ImU32 tint = occurrence.highlighted ? accent : neutral;
        draw->AddLine(*anchor, tip, outline, 2.5f * dpi);
        draw->AddLine(*anchor, tip, tint, 1.0f * dpi);
        draw->AddCircleFilled(*anchor, 2.0f * dpi, tint);
        draw->AddRectFilled(bubble.Min, bubble.Max, outline, 4.0f * dpi);
        draw->AddText({corner.x + 6.0f * dpi, corner.y + 3.0f * dpi}, tint, label.c_str());
        occupied.push_back(bubble);
        break;
      }
    };

    for (const auto &occurrence : occurrences)
      if (occurrence.highlighted) callout(occurrence);
    for (const auto &occurrence : occurrences)
      if (!occurrence.highlighted) callout(occurrence);
  }
  draw->PopClipRect();
}

}  // namespace container::ui

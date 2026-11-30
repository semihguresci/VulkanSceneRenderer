#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <exception>
#include <utility>

namespace container::ui {
namespace {

constexpr std::array kIdsFilterStatuses{
    BimIdsUiFindingStatus::Failed, BimIdsUiFindingStatus::Unsupported, BimIdsUiFindingStatus::Invalid,
    BimIdsUiFindingStatus::Passed, BimIdsUiFindingStatus::NotApplicable};

const char *IdsStatusLabel(BimIdsUiFindingStatus status) {
  switch (status) {
    case BimIdsUiFindingStatus::Passed: return "Passed";
    case BimIdsUiFindingStatus::Failed: return "Failed";
    case BimIdsUiFindingStatus::NotApplicable: return "Not applicable";
    case BimIdsUiFindingStatus::Unsupported: return "Unsupported";
    case BimIdsUiFindingStatus::Invalid: return "Invalid";
  }
  return "Invalid";
}

ImU32 IdsStatusColor(BimIdsUiFindingStatus status) {
  switch (status) {
    case BimIdsUiFindingStatus::Passed: return IM_COL32(153, 217, 169, 255);
    case BimIdsUiFindingStatus::Failed:
    case BimIdsUiFindingStatus::Invalid: return IM_COL32(255, 163, 125, 255);
    case BimIdsUiFindingStatus::Unsupported: return IM_COL32(255, 197, 111, 255);
    case BimIdsUiFindingStatus::NotApplicable: return ImGui::GetColorU32(ImGuiCol_TextDisabled);
  }
  return ImGui::GetColorU32(ImGuiCol_Text);
}

bool MatchesIdsFinding(const BimIdsValidationUiRow &row, std::string_view query) {
  if (query.empty()) return true;
  const std::array<std::string_view, 10> fields{IdsStatusLabel(row.status), row.specificationName,
      row.specificationId, row.requirementId, row.facet, row.elementName, row.elementIdentity,
      row.expected, row.observed, row.reason};
  return std::ranges::any_of(fields, [query](std::string_view field) {
    return std::ranges::search(field, query, [](unsigned char first, unsigned char second) {
      return std::tolower(first) == std::tolower(second);
    }).begin() != field.end();
  });
}

void DrawIdsDetail(const char *label, const std::string &value) {
  if (!value.empty()) {
    ImGui::TextDisabled("%s", label);
    ImGui::TextWrapped("%s", value.c_str());
  }
}

} // namespace

void GuiManager::setBimIdsValidationUiState(BimIdsValidationUiState state) {
  if (state.idsPath != bimIdsValidationUiState_.idsPath) bimIdsPathInput_ = state.idsPath;
  bimIdsValidationUiState_ = std::move(state);
  bimIdsMatchesDirty_ = true;
}

BimIdsValidationUiRequests GuiManager::consumeBimIdsValidationUiRequests() {
  return std::exchange(bimIdsValidationUiRequests_, {});
}

void GuiManager::drawBimIdsValidationPanel() {
  if (!ImGui::TreeNode("IDS Validation")) return;

  const auto &state = bimIdsValidationUiState_;
  auto &requests = bimIdsValidationUiRequests_;
  const auto &style = ImGui::GetStyle();
  const float available = ImGui::GetContentRegionAvail().x;
  const float right = ImGui::GetCursorScreenPos().x + available;
  const auto sameLineIfFits = [&](const char *label) {
    const float width = ImGui::CalcTextSize(label).x + 2.0f * style.FramePadding.x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
  };
  const auto stageIdsPath = [&](const std::string &path) {
    auto extension = util::pathToUtf8(util::pathFromUtf8(path).extension());
    std::ranges::transform(extension, extension.begin(), [](unsigned char ch) {
      return static_cast<char>(std::tolower(ch));
    });
    if (extension != ".ids") {
      bimIdsPickerError_ = "Choose an IDS (.ids) file.";
      return;
    }
    bimIdsPathInput_ = path;
    bimIdsPickerError_.clear();
    requests.loadIdsPath = path;
  };

  ImGui::TextDisabled("IFC model");
  ImGui::TextWrapped("%s", state.modelPath.empty() ? "No supported IFC loaded" : state.modelPath.c_str());
  ImGui::BeginDisabled(state.running);
  ImGui::SetNextItemWidth(-1.0f);
  const bool enter = ImGui::InputTextWithHint("##IdsPath", "IDS file path", &bimIdsPathInput_, ImGuiInputTextFlags_EnterReturnsTrue);
  if (ImGui::IsItemEdited()) bimIdsPickerError_.clear();
  if (ImGui::Button("Browse IDS...")) {
    try {
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      if (const auto file = PickNativeBimIdsPath(owner)) stageIdsPath(util::pathToUtf8(*file));
    } catch (const std::exception &error) {
      bimIdsPickerError_ = error.what();
    }
  }
  sameLineIfFits("Use IDS file");
  const bool canStage = !bimIdsPathInput_.empty() && bimIdsPathInput_ != state.idsPath;
  ImGui::BeginDisabled(!canStage);
  const bool stageClicked = ImGui::Button("Use IDS file");
  ImGui::EndDisabled();
  if ((stageClicked || enter) && canStage) {
    try {
      stageIdsPath(bimIdsPathInput_);
    } catch (const std::exception &error) {
      bimIdsPickerError_ = error.what();
    }
  }
  if (!bimIdsPickerError_.empty()) ImGui::TextWrapped("%s", bimIdsPickerError_.c_str());

  ImGui::BeginDisabled(!state.canRun || bimIdsPathInput_ != state.idsPath || requests.loadIdsPath.has_value());
  if (ImGui::Button("Run validation")) requests.run = true;
  ImGui::EndDisabled();
  ImGui::EndDisabled();
  if (state.running) {
    sameLineIfFits("Cancel");
    if (ImGui::Button("Cancel")) requests.cancel = true;
  } else if (!state.idsPath.empty() || !bimIdsPathInput_.empty() || state.reportReady) {
    sameLineIfFits("Clear validation");
    if (ImGui::Button("Clear validation")) {
      requests.clear = true;
      bimIdsPathInput_.clear();
      bimIdsPickerError_.clear();
    }
  }
  if (!state.running) DrawIdsDetail("Outcome", state.outcome);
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
  if (state.findings.empty()) {
    ImGui::TextDisabled("No individual findings");
  } else {
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##IdsFindingsSearch", "Search findings", &bimIdsFindingsSearch_)) bimIdsMatchesDirty_ = true;
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::Combo("##IdsFindingStatus", &bimIdsStatusFilter_,
                     "All statuses\0Failed\0Unsupported\0Invalid\0Passed\0Not applicable\0"))
      bimIdsMatchesDirty_ = true;
    ImGui::SetItemTooltip("Filter finding status");
    if ((!bimIdsFindingsSearch_.empty() || bimIdsStatusFilter_ != 0) && ImGui::SmallButton("Reset filters")) {
      bimIdsFindingsSearch_.clear();
      bimIdsStatusFilter_ = 0;
      bimIdsMatchesDirty_ = true;
    }

    if (std::exchange(bimIdsMatchesDirty_, false)) {
      bimIdsMatches_.clear();
      for (size_t index = 0; index < state.findings.size(); ++index) {
        const auto &row = state.findings[index];
        if ((bimIdsStatusFilter_ == 0 || row.status == kIdsFilterStatuses[static_cast<size_t>(bimIdsStatusFilter_ - 1)]) &&
            MatchesIdsFinding(row, bimIdsFindingsSearch_))
          bimIdsMatches_.push_back(index);
      }
    }
    ImGui::TextDisabled("%zu of %zu findings", bimIdsMatches_.size(), state.findings.size());
    if (bimIdsMatches_.empty()) ImGui::TextDisabled("No findings match the filters");

    const bool separateColumns = available >= ImGui::GetFontSize() * 16.0f;
    const float statusWidth = ImGui::CalcTextSize("Not applicable").x + 2.0f * style.CellPadding.x;
    const float tableHeight = ImGui::GetTextLineHeightWithSpacing() *
        static_cast<float>(std::min(bimIdsMatches_.size() + 1, size_t{8})) + 2.0f * style.CellPadding.y;
    if (!bimIdsMatches_.empty() && ImGui::BeginTable("##IdsFindings", separateColumns ? 2 : 1,
          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
          ImGuiTableFlags_NoSavedSettings, {0.0f, tableHeight})) {
      if (separateColumns) ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthFixed, statusWidth);
      ImGui::TableSetupColumn("Finding", ImGuiTableColumnFlags_WidthStretch);
      ImGui::TableSetupScrollFreeze(0, 1);
      ImGui::TableHeadersRow();
      ImGuiListClipper clipper;
      clipper.Begin(static_cast<int>(bimIdsMatches_.size()));
      while (clipper.Step()) {
        for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
          const auto rowIndex = bimIdsMatches_[static_cast<size_t>(index)];
          const auto &row = state.findings[rowIndex];
          const auto &specification = row.specificationName.empty() ? row.specificationId : row.specificationName;
          const auto &element = row.elementName.empty() ? row.elementIdentity : row.elementName;
          std::string title = specification;
          if (!element.empty()) {
            if (!title.empty()) title += "  |  ";
            title += element;
          }
          if (title.empty()) title = row.reason;
          const auto *status = IdsStatusLabel(row.status);
          const auto caption = separateColumns || title.empty() ? std::string(status) : std::string(status) + "  |  " + title;

          ImGui::PushID(static_cast<int>(rowIndex));
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          const auto position = ImGui::GetCursorScreenPos();
          const float width = ImGui::GetContentRegionAvail().x;
          if (ImGui::Selectable("##IdsFinding", state.selectedFinding == rowIndex, ImGuiSelectableFlags_SpanAllColumns))
            requests.selectFinding = rowIndex;
          ImGui::SetItemTooltip("%s", title.c_str());
          auto *draw = ImGui::GetWindowDrawList();
          draw->PushClipRect(position, {position.x + width, position.y + ImGui::GetTextLineHeight()}, true);
          draw->AddText(position, IdsStatusColor(row.status), caption.c_str());
          draw->PopClipRect();
          if (separateColumns) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(title.c_str());
            ImGui::SetItemTooltip("%s", title.c_str());
          }
          ImGui::PopID();
        }
      }
      ImGui::EndTable();
    }
  }

  if (state.selectedFinding && *state.selectedFinding < state.findings.size()) {
    const auto &row = state.findings[*state.selectedFinding];
    ImGui::SeparatorText("Selected finding");
    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(IdsStatusColor(row.status)), "%s", IdsStatusLabel(row.status));
    DrawIdsDetail("Specification", row.specificationName);
    DrawIdsDetail("Specification ID", row.specificationId);
    DrawIdsDetail("Requirement ID", row.requirementId);
    DrawIdsDetail("Facet", row.facet);
    DrawIdsDetail("Element", row.elementName);
    DrawIdsDetail("Element identity", row.elementIdentity);
    DrawIdsDetail("Expected", row.expected);
    DrawIdsDetail("Observed", row.observed);
    DrawIdsDetail("Reason", row.reason);
    if (row.status == BimIdsUiFindingStatus::Failed && row.canFrame) {
      if (ImGui::Button("Frame failed element")) requests.frameFinding = state.selectedFinding;
    } else if (row.status == BimIdsUiFindingStatus::Failed) {
      ImGui::TextWrapped("Framing requires a unique renderable IFC occurrence.");
    }
  }

  ImGui::SeparatorText("Export");
  ImGui::SetNextItemWidth(-1.0f);
  const auto jsonEnter = ImGui::InputTextWithHint("##IdsJsonPath", "JSON report path", &bimIdsJsonPath_,
                                               ImGuiInputTextFlags_EnterReturnsTrue);
  ImGui::BeginDisabled(bimIdsJsonPath_.empty());
  const bool jsonClicked = ImGui::Button("Export JSON");
  ImGui::EndDisabled();
  if (!bimIdsJsonPath_.empty() && (jsonClicked || jsonEnter)) requests.exportJsonPath = bimIdsJsonPath_;

  if (state.selectedFinding && *state.selectedFinding < state.findings.size()) {
    const auto &row = state.findings[*state.selectedFinding];
    if (row.status == BimIdsUiFindingStatus::Failed && row.canExportBcf) {
      ImGui::SetNextItemWidth(-1.0f);
      const auto bcfEnter = ImGui::InputTextWithHint("##IdsBcfPath", "BCF viewpoint path (.bcfv)", &bimIdsBcfPath_,
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
      ImGui::BeginDisabled(bimIdsBcfPath_.empty());
      const bool bcfClicked = ImGui::Button("Export BCF viewpoint");
      ImGui::EndDisabled();
      ImGui::SetItemTooltip("Export the selected failing element and current view.");
      if (!bimIdsBcfPath_.empty() && (bcfClicked || bcfEnter)) requests.exportBcfPath = bimIdsBcfPath_;
    }
  }
  ImGui::TreePop();
}

} // namespace container::ui

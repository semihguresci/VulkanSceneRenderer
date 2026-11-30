#include "Container/utility/GuiManager.h"

#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <exception>
#include <format>
#include <utility>

namespace container::ui {
namespace {

void DrawScheduleTaskState(util::BimScheduleTaskState state) {
  using State = util::BimScheduleTaskState;
  switch (state) {
    case State::Pending: ImGui::TextDisabled("Pending"); break;
    case State::InProgress: ImGui::TextColored({0.51f, 0.74f, 1.0f, 1.0f}, "In progress"); break;
    case State::Complete: ImGui::TextColored({0.60f, 0.85f, 0.66f, 1.0f}, "Complete"); break;
    case State::Unknown: ImGui::TextColored({1.0f, 0.75f, 0.36f, 1.0f}, "Unknown"); break;
  }
}

} // namespace

void GuiManager::setBimConstructionScheduleUiState(BimConstructionScheduleUiState state) {
  if (state.sourcePath != bimConstructionScheduleUiState_.sourcePath || state.rows.empty())
    selectedBimConstructionScheduleTask_.clear();
  bimConstructionScheduleUiState_ = std::move(state);
}

BimConstructionScheduleUiRequests GuiManager::consumeBimConstructionScheduleUiRequests() {
  return std::exchange(bimConstructionScheduleUiRequests_, {});
}

void GuiManager::drawBimConstructionSchedule() {
  if (!ImGui::TreeNode("Construction Schedule")) return;

  const auto &state = bimConstructionScheduleUiState_;
  auto &requests = bimConstructionScheduleUiRequests_;
  const auto &style = ImGui::GetStyle();
  const float contentWidth = ImGui::GetContentRegionAvail().x;

  ImGui::SetNextItemWidth(-1.0f);
  const auto enter = ImGui::InputTextWithHint("##ScheduleCsvPath", "Schedule CSV path", &bimConstructionScheduleImportPath_,
                                             ImGuiInputTextFlags_EnterReturnsTrue);
  if (ImGui::IsItemEdited()) bimConstructionSchedulePickerError_.clear();
  if (ImGui::Button("Browse CSV...")) {
    try {
      auto *owner = static_cast<GLFWwindow *>(ImGui::GetMainViewport()->PlatformHandle);
      if (const auto path = PickNativeBimScheduleCsvPath(owner)) {
        bimConstructionScheduleImportPath_ = util::pathToUtf8(*path);
        bimConstructionSchedulePickerError_.clear();
      }
    } catch (const std::exception &error) {
      bimConstructionSchedulePickerError_ = error.what();
    }
  }
  if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize("Import schedule").x +
      style.FramePadding.x * 2.0f <= contentWidth)
    ImGui::SameLine();
  ImGui::BeginDisabled(bimConstructionScheduleImportPath_.empty());
  const bool importClicked = ImGui::Button("Import schedule");
  ImGui::EndDisabled();
  if ((importClicked || enter) && !bimConstructionScheduleImportPath_.empty()) {
    requests.importPath = bimConstructionScheduleImportPath_;
    bimConstructionSchedulePickerError_.clear();
  }

  if (!bimConstructionSchedulePickerError_.empty())
    ImGui::TextWrapped("%s", bimConstructionSchedulePickerError_.c_str());
  if (!state.diagnostic.empty()) {
    if (state.diagnosticIsError) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.64f, 0.49f, 1.0f));
    ImGui::TextWrapped("%s", state.diagnostic.c_str());
    if (state.diagnosticIsError) ImGui::PopStyleColor();
  }

  if (state.rows.empty()) {
    if (state.diagnostic.empty()) ImGui::TextDisabled("No schedule imported");
    ImGui::TreePop();
    return;
  }

  ImGui::SeparatorText("Playback");
  if (!state.sourcePath.empty()) ImGui::TextWrapped("%s", state.sourcePath.c_str());
  ImGui::BeginDisabled(!state.enabled && !state.canEnable);
  if (ImGui::Button(state.enabled ? "Exit playback###SchedulePlayback" : "Enable playback###SchedulePlayback"))
    requests.enabled = !state.enabled;
  ImGui::EndDisabled();
  if (ImGui::GetItemRectSize().x + style.ItemSpacing.x + ImGui::CalcTextSize("Clear schedule").x +
      style.FramePadding.x * 2.0f <= contentWidth)
    ImGui::SameLine();
  if (ImGui::Button("Clear schedule")) requests.clear = true;
  if (state.enabled) ImGui::TextWrapped("Exit playback to restore the previous model visibility.");
  else if (!state.canEnable && state.diagnostic.empty()) ImGui::TextWrapped("Playback needs a resolved IFC occurrence.");

  ImGui::TextUnformatted("Playback track");
  ImGui::SetNextItemWidth(-1.0f);
  if (ImGui::BeginCombo("##ScheduleTrack", state.track == util::BimScheduleTrack::Planned ? "Planned" : "Actual")) {
    if (ImGui::Selectable("Planned", state.track == util::BimScheduleTrack::Planned))
      requests.track = util::BimScheduleTrack::Planned;
    if (state.track == util::BimScheduleTrack::Planned) ImGui::SetItemDefaultFocus();
    if (ImGui::Selectable("Actual", state.track == util::BimScheduleTrack::Actual))
      requests.track = util::BimScheduleTrack::Actual;
    if (state.track == util::BimScheduleTrack::Actual) ImGui::SetItemDefaultFocus();
    ImGui::EndCombo();
  }

  if (state.firstDate && state.lastDate && *state.firstDate <= *state.lastDate) {
    const int32_t first = *state.firstDate, last = *state.lastDate;
    const auto active = std::clamp(state.activeDate.value_or(first), first, last);
    auto date = active;
    if (first != last) {
      ImGui::SetNextItemWidth(-1.0f);
      ImGui::SliderScalar("##ScheduleReviewDate", ImGuiDataType_S32, &date, &first, &last, "",
                          ImGuiSliderFlags_NoInput);
      ImGui::BeginDisabled(date <= first);
      if (ImGui::ArrowButton("##PreviousScheduleDay", ImGuiDir_Left)) --date;
      ImGui::SetItemTooltip("Previous day");
      ImGui::EndDisabled();
      ImGui::SameLine();
      ImGui::BeginDisabled(date >= last);
      if (ImGui::ArrowButton("##NextScheduleDay", ImGuiDir_Right)) ++date;
      ImGui::SetItemTooltip("Next day");
      ImGui::EndDisabled();
      const auto dateWidth = ImGui::CalcTextSize("Review date  0000-00-00").x;
      if (ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + style.ItemSpacing.x + dateWidth <= contentWidth)
        ImGui::SameLine();
    }
    ImGui::Text("Review date  %s", util::FormatBimScheduleDate(date).c_str());
    if (date != active) requests.activeDate = date;
  }

  ImGui::SeparatorText("Tasks");
  const bool showStates = contentWidth >= ImGui::GetFontSize() * 17.0f;
  const bool showBindings = contentWidth >= ImGui::GetFontSize() * 27.0f;
  const float statusWidth = ImGui::CalcTextSize("In progress").x + style.CellPadding.x * 2.0f;
  const float tableHeight = ImGui::GetTextLineHeightWithSpacing() *
      static_cast<float>(std::min(state.rows.size() + 1u, size_t{8})) + style.CellPadding.y * 2.0f;
  const auto selectedRow = std::ranges::find(state.rows, selectedBimConstructionScheduleTask_,
                                             &BimConstructionScheduleUiRow::taskId);
  const auto *selected = selectedRow != state.rows.end() ? &*selectedRow : &state.rows.front();
  constexpr auto tableFlags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_ScrollY | ImGuiTableFlags_NoSavedSettings;
  if (ImGui::BeginTable("##ScheduleTasks", 1 + (showStates ? 2 : 0) + (showBindings ? 1 : 0), tableFlags,
                        {0.0f, tableHeight})) {
    ImGui::TableSetupColumn("Task", ImGuiTableColumnFlags_WidthStretch);
    if (showStates) {
      ImGui::TableSetupColumn("Planned", ImGuiTableColumnFlags_WidthFixed, statusWidth);
      ImGui::TableSetupColumn("Actual", ImGuiTableColumnFlags_WidthFixed, statusWidth);
    }
    if (showBindings) ImGui::TableSetupColumn("Bindings", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8.0f);
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableHeadersRow();
    ImGuiListClipper rows;
    rows.Begin(static_cast<int>(state.rows.size()));
    while (rows.Step()) {
      for (int index = rows.DisplayStart; index < rows.DisplayEnd; ++index) {
        const auto &row = state.rows[static_cast<size_t>(index)];
        ImGui::PushID(index);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        const auto position = ImGui::GetCursorScreenPos();
        const auto width = ImGui::GetContentRegionAvail().x;
        if (ImGui::Selectable("##ScheduleTask", &row == selected, ImGuiSelectableFlags_SpanAllColumns)) {
          selectedBimConstructionScheduleTask_ = row.taskId;
          selected = &row;
        }
        auto *drawList = ImGui::GetWindowDrawList();
        drawList->PushClipRect(position, {position.x + width, position.y + ImGui::GetTextLineHeight()}, true);
        drawList->AddText(position, ImGui::GetColorU32(ImGuiCol_Text), row.taskId.c_str());
        drawList->PopClipRect();
        if (showStates) {
          ImGui::TableNextColumn();
          DrawScheduleTaskState(row.plannedState);
          ImGui::TableNextColumn();
          DrawScheduleTaskState(row.actualState);
        }
        if (showBindings) {
          ImGui::TableNextColumn();
          ImGui::TextUnformatted(row.mapping.c_str());
          ImGui::SetItemTooltip("%s", row.mapping.c_str());
        }
        ImGui::PopID();
      }
    }
    ImGui::EndTable();
  }

  ImGui::TextWrapped("%s  |  %s", selected->taskId.c_str(), selected->action.c_str());
  ImGui::TextWrapped("%s", selected->dates.c_str());
  if (!showStates) {
    ImGui::TextUnformatted("Planned");
    ImGui::SameLine();
    DrawScheduleTaskState(selected->plannedState);
    ImGui::TextUnformatted("Actual");
    ImGui::SameLine();
    DrawScheduleTaskState(selected->actualState);
  }
  if (selected->actualState == util::BimScheduleTaskState::Unknown)
    ImGui::TextWrapped("Actual progress is unknown when start or finish is missing.");
  ImGui::TextWrapped("%s", selected->mapping.c_str());
  if (selected->targets.size() == 1) {
    if (ImGui::Button("Show occurrence")) requests.selectObjectIndex = selected->targets.front();
  } else if (!selected->targets.empty()) {
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##ScheduleOccurrence", "Show occurrence...", ImGuiComboFlags_HeightRegular)) {
      ImGuiListClipper targets;
      targets.Begin(static_cast<int>(selected->targets.size()));
      while (targets.Step()) {
        for (int index = targets.DisplayStart; index < targets.DisplayEnd; ++index) {
          const auto label = std::format("Occurrence {} of {}", index + 1, selected->targets.size());
          if (ImGui::Selectable(label.c_str())) requests.selectObjectIndex = selected->targets[static_cast<size_t>(index)];
        }
      }
      ImGui::EndCombo();
    }
  }
  ImGui::TreePop();
}

} // namespace container::ui

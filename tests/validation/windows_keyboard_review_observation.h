#pragma once

#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace keyboard_review_test {

inline std::unordered_map<ImGuiID, std::string> widgetLabels;
inline nlohmann::json inspectedProperty;
inline nlohmann::json renderedMeasurement;
inline nlohmann::json diagnosticsTiming;
inline int diagnosticsTimingGuiFrame{};
inline std::unordered_map<std::string, ImRect> nativeWidgets;
inline int nativeWidgetsFrame{};
inline nlohmann::json passDetails;
inline int passDetailsFrame{};
inline std::string passSearch;
inline int passSearchFrame{};
inline std::string diagnosticsSection;
inline int diagnosticsSectionFrame{};
inline nlohmann::json diagnosticsOverview;
inline int diagnosticsOverviewFrame{};
inline nlohmann::json diagnosticsLogs;
inline int diagnosticsLogsFrame{};
inline nlohmann::json diagnosticsWindowDetails;
inline int diagnosticsWindowDetailsFrame{};
inline std::optional<ImVec2> replayMousePosition;

inline void ApplyReplayMousePosition() {
  if (replayMousePosition)
    ImGui::GetIO().AddMousePosEvent(replayMousePosition->x, replayMousePosition->y);
}

inline bool ObserveWidget(std::string_view label, bool result) {
  if (const auto id = ImGui::GetItemID()) widgetLabels.insert_or_assign(id, label);
  return result;
}

inline bool ObserveNativeWidget(std::string_view label, bool result) {
  ObserveWidget(label, result);
  const int frame = ImGui::GetFrameCount();
  if (nativeWidgetsFrame != frame) {
    nativeWidgetsFrame = frame;
    nativeWidgets.clear();
  }
  if (ImGui::IsItemVisible() && !(GImGui->LastItemData.ItemFlags & ImGuiItemFlags_Disabled)) {
    const auto origin = ImGui::GetMainViewport()->Pos;
    const auto lower = ImGui::GetItemRectMin(), upper = ImGui::GetItemRectMax();
    const auto clip = ImGui::GetCurrentWindow()->ClipRect;
    const ImRect target({std::max(lower.x, clip.Min.x) - origin.x, std::max(lower.y, clip.Min.y) - origin.y},
                        {std::min(upper.x, clip.Max.x) - origin.x, std::min(upper.y, clip.Max.y) - origin.y});
    if (target.GetWidth() > 0 && target.GetHeight() > 0)
      nativeWidgets.insert_or_assign(std::string(label), target);
  }
  return result;
}

inline void ObservePassDetails(const auto &pass) {
  const auto *window = ImGui::GetCurrentWindow();
  passDetailsFrame = ImGui::GetFrameCount();
  passDetails = {{"name", pass.name}, {"requested", pass.enabled}, {"protected", pass.locked},
                 {"popup", (window->RootWindow->Flags & ImGuiWindowFlags_Popup) != 0},
                 {"visible", ImGui::IsItemVisible()}};
  if (pass.passId)
    passDetails["id"] = *pass.passId;
}

inline void ObservePassSearch(std::string_view search) {
  if (ImGui::IsItemVisible()) {
    passSearchFrame = ImGui::GetFrameCount();
    passSearch = search;
  }
}

inline void ObserveDiagnosticsSection(std::string_view section) {
  diagnosticsSection = section;
  diagnosticsSectionFrame = ImGui::GetFrameCount();
}

inline void ObserveDiagnosticsOverview(std::string_view renderer, std::string_view display) {
  diagnosticsOverview = {{"renderer", renderer}, {"display", display}};
  diagnosticsOverviewFrame = ImGui::GetFrameCount();
}

inline void ObserveDiagnosticsLogs(std::string_view search, std::size_t matches, bool split) {
  diagnosticsLogs = {{"search", search}, {"matches", matches}, {"split", split}};
  diagnosticsLogsFrame = ImGui::GetFrameCount();
}

inline void ObserveDiagnosticsLogDetails(uint64_t sequence, std::string_view message, std::size_t occurrences) {
  const auto *window = ImGui::GetCurrentWindow();
  diagnosticsLogs["detail"] = {{"sequence", sequence}, {"message", message}, {"occurrences", occurrences},
                                {"popup", (window->RootWindow->Flags & ImGuiWindowFlags_Popup) != 0}};
}

inline void ObserveDiagnosticsWindow(const auto &window, std::string_view changes) {
  diagnosticsWindowDetails = {{"client", window.client}, {"framebuffer", window.framebuffer},
                              {"uiScale", window.uiScale}, {"backBuffer", window.backBuffer},
                              {"mode", window.mode}, {"visibility", window.visibility}, {"changes", changes}};
  diagnosticsWindowDetailsFrame = ImGui::GetFrameCount();
}

inline void ObserveDiagnosticsWindowMetric(std::string_view label, std::string_view value) {
  ObserveNativeWidget(label, false);
  if (ImGui::IsItemVisible())
    diagnosticsWindowDetails["summary"][std::string(label)] = value;
}

inline void ObserveDiagnosticsLatestChange(std::string_view caption) {
  if (ImGui::IsItemVisible())
    diagnosticsWindowDetails["latestChange"] = caption;
}

inline void ObserveDiagnosticsHistoryRow(std::string_view title, std::string_view description) {
  if (ImGui::IsItemVisible())
    diagnosticsWindowDetails["historyRows"].push_back({{"title", title}, {"description", description}});
}

inline void ObserveProperty(std::string_view guid, std::string_view filter,
                            std::string_view label, std::string_view value) {
  if (label == "ReviewCheckRating" && filter == label && ImGui::IsItemVisible()) {
    inspectedProperty = {{"guid", guid}, {"filter", filter}, {"name", label}, {"value", value}};
  }
}

inline void ObserveMeasurement(double value, std::string_view annotation) {
  renderedMeasurement = {{"canonicalValue", value}, {"label", annotation}};
}

} // namespace keyboard_review_test

#pragma once

#include <imgui_internal.h>
#include <nlohmann/json.hpp>

#include <string>
#include <string_view>
#include <unordered_map>

namespace keyboard_review_test {

inline std::unordered_map<ImGuiID, std::string> widgetLabels;
inline nlohmann::json inspectedProperty;
inline nlohmann::json renderedMeasurement;
inline nlohmann::json diagnosticsTiming;
inline int diagnosticsTimingGuiFrame{};

inline bool ObserveWidget(std::string_view label, bool result) {
  if (const auto id = ImGui::GetItemID()) widgetLabels.insert_or_assign(id, label);
  return result;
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

#pragma once

#include "docked_editor_shell_x11_probe.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/utility/GuiManager.h"

#include <algorithm>
#include <string>
#include <string_view>

namespace bim_editor_probe {
using editor_shell_probe::Json;

inline int widgetFrame = -1;
inline Json controls = Json::object();
inline Json rows = Json::object();
inline Json draft = nullptr;
inline int draftFrame = -1;

inline void beginObservation() {
  const int frame = ImGui::GetFrameCount();
  if (widgetFrame == frame) return;
  widgetFrame = frame;
  controls.clear();
  rows.clear();
}

inline bool control(std::string_view name, bool result) {
  beginObservation();
  if (ImGui::IsItemVisible()) {
    const auto& clip = ImGui::GetCurrentWindowRead()->ClipRect;
    const auto min = ImGui::GetItemRectMin();
    const auto max = ImGui::GetItemRectMax();
    const float x0 = std::max(min.x, clip.Min.x);
    const float y0 = std::max(min.y, clip.Min.y);
    const float x1 = std::min(max.x, clip.Max.x);
    const float y1 = std::min(max.y, clip.Max.y);
    if (x1 - x0 > 4.0f && y1 - y0 > 4.0f) {
      controls[std::string(name)] = {
          {"point", editor_shell_probe::clientPoint({(x0 + x1) / 2.0f, (y0 + y1) / 2.0f})},
          {"id", ImGui::GetItemID()}};
    }
  }
  return result;
}

inline bool bimRow(std::string_view guid, uint32_t object, bool selected, bool activated) {
  beginObservation();
  rows[std::string(guid)] = {{"object", object}, {"selected", selected}};
  return control(guid, activated);
}

inline Json point(const container::ui::MeasurementCandidate& candidate) {
  return {{"world", {candidate.worldPosition.x, candidate.worldPosition.y, candidate.worldPosition.z}},
      {"vertex", candidate.kind == container::renderer::MeasurementSnapKind::Vertex},
      {"occurrence", candidate.occurrenceLabel},
      {"guid", candidate.annotationSource ? candidate.annotationSource->object.ifcGuid : std::string{}}};
}

inline Json measurement(const container::util::ReviewMeasurement& record) {
  auto anchors = Json::array();
  for (const auto& anchor : record.anchors) {
    anchors.push_back({
        {"world", anchor.worldPosition}, {"geometry", anchor.fromGeometry},
        {"vertex", anchor.snapKind == container::util::ReviewMeasurementSnapKind::Vertex},
        {"guid", anchor.source ? anchor.source->object.ifcGuid : std::string{}}});
  }
  return {{"id", record.id}, {"value", record.canonicalValue},
      {"metres", record.canonicalUnit == container::util::ReviewMeasurementCanonicalUnit::Meters},
      {"anchors", std::move(anchors)}};
}

inline void addTo(Json& state) {
  beginObservation();
  const auto& gui = *ImGui::GetCurrentContext();
  const auto* mainViewport = ImGui::GetMainViewport();
  state["bimUi"] = {
      {"controls", controls}, {"rows", rows}, {"navigationId", gui.NavId},
      {"activeId", gui.ActiveId}, {"navigationWindow", gui.NavWindow ? gui.NavWindow->Name : ""},
      {"mainViewport", mainViewport->ID},
      {"measurementPanel", editor_shell_probe::window("Measurements")},
      {"draft", draftFrame == gui.FrameCount ? draft : Json(nullptr)}};
  if (const auto* panel = ImGui::FindWindowByName("Measurements"); panel && panel->Viewport)
    state["bimUi"]["measurementViewport"] = panel->Viewport->ID;
}
}  // namespace bim_editor_probe

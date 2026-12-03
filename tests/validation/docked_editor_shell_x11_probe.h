#pragma once

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>

namespace editor_shell_probe {
using Json = nlohmann::json;
inline Json widgets = Json::object();
inline Json video = Json::object();
inline int widgetFrame = -1;
inline int videoImageFrame = -1;
inline ImVec2 videoImageMin, videoImageMax, videoClipMin, videoClipMax;

inline Json clientPoint(ImVec2 point) {
  const auto origin = ImGui::GetMainViewport()->Pos;
  return {point.x - origin.x, point.y - origin.y};
}

inline bool observe(const char* label, bool result) {
  const int frame = ImGui::GetFrameCount();
  if (widgetFrame != frame) {
    widgetFrame = frame;
    widgets.clear();
  }
  if (ImGui::IsItemVisible()) {
    const auto min = ImGui::GetItemRectMin();
    const auto max = ImGui::GetItemRectMax();
    widgets[label] = clientPoint({(min.x + max.x) * .5f, (min.y + max.y) * .5f});
  }
  return result;
}

inline void treeArrow(const std::string& label) {
  const int frame = ImGui::GetFrameCount();
  if (widgetFrame != frame) {
    widgetFrame = frame;
    widgets.clear();
  }
  if (ImGui::IsItemVisible()) {
    const auto min = ImGui::GetItemRectMin();
    const auto max = ImGui::GetItemRectMax();
    widgets[label] = clientPoint({min.x + ImGui::GetTreeNodeToLabelSpacing() * .4f, (min.y + max.y) * .5f});
  }
}

#define EDITOR_SHELL_WIDGET(name) \
  template<class... Args> bool name(const char* label, Args&&... args) { \
    return observe(label, ImGui::name(label, std::forward<Args>(args)...)); \
  }
EDITOR_SHELL_WIDGET(BeginMenu)
EDITOR_SHELL_WIDGET(MenuItem)
EDITOR_SHELL_WIDGET(TreeNode)
EDITOR_SHELL_WIDGET(InputText)
EDITOR_SHELL_WIDGET(InputTextWithHint)
EDITOR_SHELL_WIDGET(Button)
#undef EDITOR_SHELL_WIDGET

inline Json window(const char* name) {
  const auto* panel = ImGui::FindWindowByName(name);
  if (!panel) return nullptr;
  return {{"position", clientPoint(panel->Pos)}, {"size", {panel->Size.x, panel->Size.y}},
      {"dockId", panel->DockId}, {"visible", panel->LastFrameActive == ImGui::GetFrameCount() &&
          !panel->Hidden && !panel->Collapsed}};
}

template<class Snapshot>
void snapshot(Snapshot&& state) {
  static const char* directory = std::getenv("CONTAINER_EDITOR_SHELL_PROBE");
  if (!directory) return;
  static unsigned long long completed{};
  const auto root = std::filesystem::path(directory);
  unsigned long long serial{};
  if (!(std::ifstream(root / "observe") >> serial) || serial <= completed) return;
  auto result = state();
  result["serial"] = serial;
  const auto frame = ImGui::GetFrameCount();
  result["widgets"] = widgetFrame == frame ? widgets : Json::object();
  result["sceneControls"] = window("Scene Controls");
  result["videoReview"] = window("Video review");
  result["statusBar"] = window("##EditorStatus");
  const auto scale = ImGui::GetIO().DisplayFramebufferScale;
  result["framebufferScale"] = {scale.x, scale.y};
  result["styleDpiScale"] = ImGui::GetStyle().FontScaleDpi;
  result["wantCaptureMouse"] = ImGui::GetIO().WantCaptureMouse;
  result["wantTextInput"] = ImGui::GetIO().WantTextInput;
  result["video"] = video;
  if (videoImageFrame == frame) {
    result["video"]["image"] = {clientPoint(videoImageMin), clientPoint(videoImageMax)};
    result["video"]["clip"] = {clientPoint(videoClipMin), clientPoint(videoClipMax)};
  }
  const auto* central = ImGui::DockBuilderGetCentralNode(ImHashStr("VulkanSceneRenderer Workspace"));
  if (central) {
    result["central"] = {{"position", clientPoint(central->Pos)}, {"size", {central->Size.x, central->Size.y}}};
  }
  {
    std::ofstream output(root / "snapshot.tmp", std::ios::binary);
    output << result.dump() << '\n';
    if (!output) return;
  }
  std::filesystem::rename(root / "snapshot.tmp", root / "snapshot.json");
  completed = serial;
}

} // namespace editor_shell_probe

#include "Container/utility/GuiManager.h"

#include "Container/utility/A2uiPanel.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace container::ui {

namespace {

constexpr std::size_t kReplayBytes = 256 * 1024;
constexpr std::size_t kReplayMessageBytes = 32 * 1024;
constexpr std::size_t kReplayMessageCount = 256;
constexpr int kReplayJsonDepth = 32;
constexpr double kReplayIntervalSeconds = 0.8;

std::vector<std::string> readA2uiReplay(const std::filesystem::path& path) {
  if (!std::filesystem::is_regular_file(path))
    throw std::runtime_error("Choose a local A2UI JSONL file.");
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("Could not open the A2UI replay.");
  std::string bytes(kReplayBytes + 1, '\0');
  input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  const auto size = static_cast<std::size_t>(input.gcount());
  if (input.bad() || size > kReplayBytes)
    throw std::runtime_error("Could not read the replay within the 256 KiB limit.");
  bytes.resize(size);
  if (bytes.starts_with("\xEF\xBB\xBF")) bytes.erase(0, 3);

  std::vector<std::string> messages;
  std::istringstream lines(std::move(bytes));
  for (std::string line; std::getline(lines, line);) {
    if (line.find_first_not_of(" \t\r") == std::string::npos) continue;
    if (line.size() > kReplayMessageBytes || messages.size() == kReplayMessageCount)
      throw std::runtime_error("A replay supports at most 256 messages of 32 KiB each.");
    messages.push_back(std::move(line));
  }
  if (messages.empty()) throw std::runtime_error("The replay contains no A2UI messages.");
  return messages;
}

nlohmann::json parseA2uiReplayMessage(const std::string& line) {
  const auto checkDepth = [](int depth, nlohmann::json::parse_event_t, nlohmann::json&) {
    if (depth > kReplayJsonDepth)
      throw std::runtime_error("The A2UI message exceeds the JSON depth limit.");
    return true;
  };
  return nlohmann::json::parse(line, checkDepth, false);
}

} // namespace

struct GuiManager::A2uiReplayPanelState {
  a2ui::SurfaceStore surfaces;
  std::vector<std::string> messages;
  std::string path, fileError;
  std::size_t cursor{};
  uint64_t generation{};
  double nextMessageAt{};
  bool active{}, playing{};

  void restart() {
    generation = surfaces.beginSession();
    cursor = 0;
    active = true;
    playing = false;
    fileError.clear();
  }

  void load(const std::filesystem::path& file) {
    playing = false;
    try {
      auto loaded = readA2uiReplay(file);
      messages = std::move(loaded);
      restart();
    } catch (const std::exception& error) {
      fileError = error.what();
    }
  }

  [[nodiscard]] bool hasNext() const { return active && cursor < messages.size(); }

  void next() {
    if (!hasNext()) return;
    fileError.clear();
    const auto& line = messages[cursor++];
    try {
      const auto message = parseA2uiReplayMessage(line);
      if (message.is_discarded()) {
        fileError = "This replay message is not valid JSON.";
      } else {
        (void)surfaces.apply(generation, message);
      }
    } catch (const std::exception& error) {
      fileError = error.what();
    }
    if (!hasNext()) playing = false;
  }

  void cancel() {
    surfaces.cancelSession();
    active = false;
    playing = false;
    fileError.clear();
  }
};

void GuiManager::openA2uiReplay(const std::filesystem::path& file) {
  if (!a2uiReplayPanel_) a2uiReplayPanel_ = std::make_shared<A2uiReplayPanelState>();
  a2uiReplayPanel_->path = util::pathToUtf8(file);
  a2uiReplayPanel_->load(file);
  assistantSurfacesVisible_ = true;
  assistantSurfacesFocus_ = true;
}

void GuiManager::drawAssistantSurfacesPanel() {
  if (!assistantSurfacesVisible_) return;
  if (!a2uiReplayPanel_) a2uiReplayPanel_ = std::make_shared<A2uiReplayPanelState>();
  auto& state = *a2uiReplayPanel_;
  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId)) {
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  }
  const float dpi = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({std::min(425.0f * dpi, work.x), std::min(470.0f * dpi, work.y)},
                          ImGuiCond_FirstUseEver);
  if (assistantSurfacesFocus_) ImGui::SetNextWindowFocus();
  if (ImGui::Begin(kAssistantSurfacesWindow, &assistantSurfacesVisible_)) {
    assistantSurfacesFocus_ = false;
    ImGui::TextUnformatted("Replay file");
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool submitted = ImGui::InputTextWithHint("##A2uiReplayPath", "Local A2UI JSONL file", &state.path,
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::Button("Open replay") || submitted) {
      try {
        state.load(util::pathFromUtf8(state.path));
      } catch (const std::exception& error) {
        state.fileError = error.what();
      }
    }
    if (!state.messages.empty()) {
      ImGui::Text("Message %zu of %zu", state.cursor, state.messages.size());
      ImGui::BeginDisabled(!state.hasNext());
      const bool next = ImGui::Button("Next message");
      ImGui::SameLine();
      if (ImGui::Button(state.playing ? "Pause###A2uiPlay" : "Play###A2uiPlay")) {
        state.playing = !state.playing;
        state.nextMessageAt = ImGui::GetTime();
      }
      ImGui::EndDisabled();
      ImGui::SameLine();
      if (ImGui::Button("Restart replay")) state.restart();
      ImGui::BeginDisabled(!state.active);
      if (ImGui::Button("Cancel replay")) state.cancel();
      ImGui::EndDisabled();
      if (next || (state.playing && ImGui::GetTime() >= state.nextMessageAt)) {
        state.next();
        state.nextMessageAt = ImGui::GetTime() + kReplayIntervalSeconds;
      }
    }
    const auto& error = state.fileError.empty() ? state.surfaces.lastError() : state.fileError;
    if (!error.empty()) ImGui::TextWrapped("%s", error.c_str());
    a2ui::drawSurfaces(state.surfaces, state.generation, [&](a2ui::Action action) {
      if (action == a2ui::Action::RefreshGpuTimings) {
        std::optional<double> measured;
        if (const auto& retired = rendererTelemetry_.latestRetiredGraphics; retired && retired->gpuPassSumMs)
          measured = *retired->gpuPassSumMs;
        state.surfaces.setGpuPassSumMs(measured);
      }
    });
  }
  ImGui::End();
}

} // namespace container::ui

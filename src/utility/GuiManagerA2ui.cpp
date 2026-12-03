#include "Container/utility/GuiManager.h"

#include "Container/utility/A2uiGpuTiming.h"
#include "Container/utility/A2uiPanel.h"
#include "Container/utility/AssistantLightEditPanel.h"
#include "Container/utility/AssistantSession.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <cstdint>
#include <format>
#include <fstream>
#include <functional>
#include <optional>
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
constexpr double kGpuTimerListIntervalSeconds = 0.5;
constexpr double kGpuMeasurementPollIntervalSeconds = 0.15;
using GpuTimingTool = std::function<nlohmann::json(std::string_view, const nlohmann::json&)>;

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

const char* providerName(assistant::Provider provider) {
  return provider == assistant::Provider::Gemini ? "Gemini" : "Local llama.cpp";
}

void drawTimingInput(const assistant::GpuTimingInput& timing) {
  ImGui::TextWrapped("%s", timing.pass.c_str());
  ImGui::TextDisabled("%u samples", timing.samples);
  if (ImGui::BeginTable("##AssistantSharedTimings", 3, ImGuiTableFlags_SizingStretchSame)) {
    ImGui::TableSetupColumn("Median");
    ImGui::TableSetupColumn("Minimum");
    ImGui::TableSetupColumn("Maximum");
    ImGui::TableHeadersRow();
    ImGui::TableNextColumn();
    ImGui::Text("%.3f ms", timing.medianMs);
    ImGui::TableNextColumn();
    ImGui::Text("%.3f ms", timing.minMs);
    ImGui::TableNextColumn();
    ImGui::Text("%.3f ms", timing.maxMs);
    ImGui::EndTable();
  }
}

} // namespace

struct GuiManager::A2uiReplayPanelState {
  a2ui::SurfaceStore surfaces;
  a2ui::GpuTimingSurface liveTiming;
  assistant::LightEditPanel lightEditor;
  assistant::Session assistantSession;
  std::optional<assistant::GpuTimingInput> completedTiming;
  std::optional<assistant::Provider> assistantProvider;
  std::string assistantModel, submittedTimingLabel;
  assistant::Output assistantOutput{assistant::Output::Panel};
  int localPort{8080};
  std::vector<std::string> messages;
  std::string path, fileError;
  std::size_t cursor{};
  uint64_t generation{};
  double nextMessageAt{}, nextTimerListAt{}, nextTimingPollAt{};
  bool active{}, playing{}, selectReplayTab{};

  void updateTimerList(const GpuTimingTool& tool, double now) {
    if (liveTiming.running() || now < nextTimerListAt) return;
    nextTimerListAt = now + kGpuTimerListIntervalSeconds;
    try {
      if (tool) liveTiming.setTimers(tool("renderer_list_gpu_timers", nlohmann::json::object()));
      else liveTiming.setUnavailable("GPU timing is unavailable in this renderer.");
    } catch (const std::exception& error) {
      liveTiming.setUnavailable(error.what());
    }
  }

  void timingAction(const GpuTimingTool& tool, std::string_view route, const nlohmann::json& args) {
    try {
      if (tool) {
        const auto receipt = tool(route, args);
        liveTiming.setMeasurement(receipt);
        if (auto parsed = assistant::parseGpuTimingReceipt(receipt)) completedTiming = std::move(parsed);
      } else {
        liveTiming.setUnavailable("GPU timing is unavailable in this renderer.");
      }
    } catch (const std::exception& error) {
      liveTiming.setUnavailable(error.what());
    }
  }

  void pollTiming(const GpuTimingTool& tool, double now) {
    if (!liveTiming.running() || now < nextTimingPollAt) return;
    nextTimingPollAt = now + kGpuMeasurementPollIntervalSeconds;
    timingAction(tool, "renderer_poll_gpu_measurement", {{"id", *liveTiming.measurementId()}});
  }

  void drawLiveTiming(const GpuTimingTool& tool, double now) {
    updateTimerList(tool, now);
    std::function<void(a2ui::Action)> activate;
    if (tool) {
      activate = [&](a2ui::Action action) {
        if (action != a2ui::Action::RefreshGpuTimings || liveTiming.running()) return;
        const auto timer = liveTiming.selectedTimer();
        if (timer.empty()) return;
        timingAction(tool, "renderer_start_gpu_measurement", {{"timer", timer}});
        nextTimingPollAt = now + kGpuMeasurementPollIntervalSeconds;
      };
    }
    a2ui::drawSurfaces(liveTiming.surfaces(), liveTiming.generation(), activate, "GPU pass timing");
    liveTiming.syncSelection();
    if (liveTiming.running() && ImGui::Button("Cancel measurement")) {
      timingAction(tool, "renderer_cancel_gpu_measurement", {{"id", *liveTiming.measurementId()}});
    }
  }

  void drawLiveAssistant() {
    using assistant::Output;
    using assistant::Provider;
    using assistant::Status;
    const bool busy = assistantSession.busy();
    const bool available = assistant::assistantHttpAvailable();
    if (!available) ImGui::TextWrapped("Live inference is unavailable in this build.");

    ImGui::BeginDisabled(busy || !available);
    ImGui::TextUnformatted("Provider");
    ImGui::SetNextItemWidth(-FLT_MIN);
    const char* providerPreview = assistantProvider ? providerName(*assistantProvider) : "Choose a provider";
    if (ImGui::BeginCombo("##AssistantProvider", providerPreview)) {
      for (const auto option : {Provider::Local, Provider::Gemini}) {
        const bool selected = assistantProvider == option;
        if (ImGui::Selectable(providerName(option), selected) && !selected) {
          assistantProvider = option;
          assistantModel.clear();
        }
        if (selected) ImGui::SetItemDefaultFocus();
      }
      ImGui::EndCombo();
    }

    if (assistantProvider) {
      ImGui::TextUnformatted("Model");
      ImGui::SetNextItemWidth(-FLT_MIN);
      ImGui::InputTextWithHint("##AssistantModel", "Configured model ID", &assistantModel);
      if (*assistantProvider == Provider::Local) {
        ImGui::TextUnformatted("Local port");
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::InputInt("##AssistantLocalPort", &localPort, 0);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Local llama.cpp server port on 127.0.0.1.");
        if (localPort < 1 || localPort > 65535) ImGui::TextDisabled("Enter a local port from 1 to 65535.");
      }
      ImGui::TextUnformatted("Answer format");
      ImGui::SetNextItemWidth(-FLT_MIN);
      if (ImGui::BeginCombo("##AssistantAnswerFormat", assistantOutput == Output::Panel ? "Panel" : "Text")) {
        if (ImGui::Selectable("Panel", assistantOutput == Output::Panel)) assistantOutput = Output::Panel;
        if (ImGui::Selectable("Text", assistantOutput == Output::Text)) assistantOutput = Output::Text;
        ImGui::EndCombo();
      }
    }
    ImGui::EndDisabled();

    ImGui::SeparatorText("Completed GPU timing");
    if (completedTiming) {
      drawTimingInput(*completedTiming);
      if (assistantProvider == Provider::Gemini)
        ImGui::TextWrapped("Gemini will receive the pass ID, sample count, and three timings shown here.");
    } else {
      ImGui::TextWrapped("Measure a pass in Live GPU timing to use its result here.");
    }

    const bool validPort = assistantProvider != Provider::Local || (localPort >= 1 && localPort <= 65535);
    if (busy) {
      if (ImGui::Button("Cancel request")) assistantSession.cancel();
    } else {
      const bool canSend = available && completedTiming && assistantProvider && validPort &&
                           assistantModel.find_first_not_of(" \t") != std::string::npos;
      ImGui::BeginDisabled(!canSend);
      const char* send = !assistantProvider ? "Explain GPU timing###AssistantSend" :
          (*assistantProvider == Provider::Gemini ? "Send timing to Gemini###AssistantSend"
                                                  : "Run local inference###AssistantSend");
      if (ImGui::Button(send) && canSend) {
        assistant::Settings settings{.provider = *assistantProvider,
                                    .model = assistantModel,
                                    .localPort = static_cast<std::uint16_t>(
                                        *assistantProvider == Provider::Local ? localPort : 8080),
                                    .output = assistantOutput};
        submittedTimingLabel = std::format("{}  |  {}  |  {}  |  {:.3f} ms median",
                                           providerName(*assistantProvider), settings.model,
                                           completedTiming->pass, completedTiming->medianMs);
        (void)assistantSession.start(std::move(settings), *completedTiming);
      }
      ImGui::EndDisabled();
    }

    const auto& result = assistantSession.result();
    if (result.status == Status::Idle) return;
    ImGui::SeparatorText("Response");
    if (!submittedTimingLabel.empty()) ImGui::TextWrapped("%s", submittedTimingLabel.c_str());
    auto& answer = assistantSession.surfaces();
    if (result.status == Status::Complete && !answer.surfaces().empty()) {
      a2ui::drawSurfaces(answer, answer.generation(), {}, "Assistant answer");
    } else if (!result.message.empty()) {
      ImGui::TextWrapped("%s", result.message.c_str());
    }
  }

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
  a2uiReplayPanel_->selectReplayTab = true;
  assistantSurfacesVisible_ = true;
  assistantSurfacesFocus_ = true;
}

void GuiManager::drawAssistantSurfacesPanel() {
  const double now = ImGui::GetTime();
  if (a2uiReplayPanel_) {
    a2uiReplayPanel_->pollTiming(gpuTimingTool_, now);
    a2uiReplayPanel_->assistantSession.poll();
  }
  if (!assistantSurfacesVisible_) {
    if (a2uiReplayPanel_) a2uiReplayPanel_->lightEditor.close(assistantLightEditTool_);
    return;
  }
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
  const auto drawReplay = [&] {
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
  };
  if (ImGui::Begin(kAssistantSurfacesWindow, &assistantSurfacesVisible_)) {
    assistantSurfacesFocus_ = false;
    if (ImGui::BeginTabBar("##AssistantSurfaceModes")) {
      if (ImGui::BeginTabItem("Live GPU timing")) {
        state.drawLiveTiming(gpuTimingTool_, now);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Live assistant")) {
        state.drawLiveAssistant();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Light editor")) {
        state.lightEditor.draw(assistantLightEditTool_);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem("Inspection")) {
        drawReviewInspectionEvidence();
        ImGui::EndTabItem();
      }
      const auto replayTabFlags = state.selectReplayTab ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
      if (ImGui::BeginTabItem("Offline replay", nullptr, replayTabFlags)) {
        state.selectReplayTab = false;
        drawReplay();
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }
  }
  ImGui::End();
  if (!assistantSurfacesVisible_) state.lightEditor.close(assistantLightEditTool_);
}

} // namespace container::ui

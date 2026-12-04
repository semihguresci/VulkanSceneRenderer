#include "Container/renderer/core/RendererFrontend.h"

#include "Container/app/AppConfig.h"
#include "Container/media/VideoExport.h"
#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <charconv>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace container::renderer {
namespace {

constexpr char windowName[] = "Video export";

bool rationalInput(const char* label, video::TimeBase& value) {
  int pair[]{value.numerator, value.denominator};
  if (!ImGui::InputInt2(label, pair)) return false;
  value = {pair[0], pair[1]};
  return true;
}

void pathInput(const char* label, std::string& path) {
  ImGui::SetNextItemWidth(-FLT_MIN);
  ImGui::InputTextWithHint("##path", label, &path);
  if (!path.empty()) ImGui::SetItemTooltip("%s", path.c_str());
}

void drawEncoderHardware(std::optional<video::VideoHardwareOptions>& options) {
  using Backend = video::VideoHardwareBackend;
  struct Choice {
    std::optional<Backend> backend;
    const char* label;
  };
  constexpr std::array choices{
      Choice{std::nullopt, "Application default"},
      Choice{Backend::Software, "Software"},
      Choice{Backend::Auto, "Automatic"},
      Choice{Backend::Vulkan, "Vulkan Video"},
      Choice{Backend::Cuda, "NVIDIA (NVENC)"},
  };
  const auto current = options ? std::optional{options->backend} : std::nullopt;
  const auto selectedChoice = std::ranges::find(choices, current, &Choice::backend);
  const auto* label = selectedChoice == choices.end() ? choices.front().label : selectedChoice->label;
  if (ImGui::BeginCombo("Encoder backend", label)) {
    for (const auto& choice : choices) {
      const bool selected = choice.backend == current;
      if (ImGui::Selectable(choice.label, selected) && !selected) {
        if (choice.backend) options = video::VideoHardwareOptions{.backend = *choice.backend};
        else options.reset();
      }
      if (selected) ImGui::SetItemDefaultFocus();
    }
    ImGui::EndCombo();
  }

  if (!options || options->backend == Backend::Software) return;
  int ordinal = -1;
  const auto& device = options->device;
  if (!device.empty()) (void)std::from_chars(device.data(), device.data() + device.size(), ordinal);
  if (ImGui::InputInt("Device ordinal", &ordinal))
    options->device = ordinal < 0 ? std::string{} : std::to_string(std::min(ordinal, 255));
  ImGui::SetItemTooltip("Use -1 for the backend's default device, or choose an ordinal from 0 to 255.");
}

} // namespace

struct RendererFrontend::VideoExportState {
  video::VideoExportJob draft;
  std::string jobPath, inputPath, outputPath, formError;
  video::TimeBase frameRate{25, 1};
  video::TimeBase inputClock{1, 1000};
  std::int64_t finalDuration{40};
  bool variable{}, explicitInputClock{};

  struct Status {
    video::VideoExportProgress progress;
    std::string message;
    bool running{}, failed{};
  };

  std::mutex mutex;
  Status status;
  std::jthread worker;

  VideoExportState() {
    draft.encoder.width = 1280;
    draft.encoder.height = 720;
    draft.encoder.timeBase = {1, 1000};
  }

  Status snapshot() {
    const std::lock_guard lock(mutex);
    return status;
  }

  void loadJob(const std::filesystem::path& path) {
    auto imported = video::readVideoExportJob(path);
    inputPath = util::pathToUtf8(imported.input);
    outputPath = util::pathToUtf8(imported.output);
    jobPath = util::pathToUtf8(path);
    variable = !imported.encoder.frameRate;
    frameRate = imported.encoder.frameRate.value_or(video::TimeBase{25, 1});
    finalDuration = variable ? imported.finalDurationPts : 40;
    explicitInputClock = imported.sourceTimeBase.has_value();
    inputClock = imported.sourceTimeBase.value_or(video::TimeBase{1, 1000});
    draft = std::move(imported);
    formError.clear();
  }

  void start() {
    auto job = draft;
    job.input = util::pathFromUtf8(inputPath);
    job.output = util::pathFromUtf8(outputPath);
    job.encoder.frameRate = variable ? std::nullopt : std::optional{frameRate};
    if (job.encoder.encoding != video::VideoEncoding::H264Mp4) job.encoder.hardware.reset();
    job.finalDurationPts = variable ? finalDuration : 0;
    const bool live = job.source == video::VideoExportSource::LiveRgb;
    const bool camera = job.source == video::VideoExportSource::RecordedCamera;
    job.sourceTimeBase = camera && explicitInputClock ? std::optional{inputClock} : std::nullopt;
    job.includesUi = job.source == video::VideoExportSource::RenderQueue && job.includesUi;
    if (!live) {
      job.liveMaxFrames = 0;
      job.liveQueueFrames = 4;
    }
    {
      const std::lock_guard lock(mutex);
      status = {.message = live ? "Waiting for live RGB frames…" : "Reading source frames…", .running = true};
    }
    try {
      worker = std::jthread([this, job = std::move(job)](std::stop_token stop) {
        try {
          auto result = video::runVideoExport(job, [&] { return stop.stop_requested(); }, [this](const auto& progress) {
            const std::lock_guard lock(mutex);
            status.progress = progress;
            status.message = "Encoding video…";
          });
          auto message = result.stopReason == "cancelled" ? "Export cancelled." :
              "Saved " + util::pathToUtf8(job.output);
          const std::lock_guard lock(mutex);
          status = {.progress = std::move(result), .message = std::move(message)};
        } catch (const std::exception& error) {
          const std::lock_guard lock(mutex);
          status.running = false;
          status.failed = true;
          status.message = error.what();
        }
      });
    } catch (const std::exception& error) {
      const std::lock_guard lock(mutex);
      status = {.message = error.what(), .failed = true};
    }
  }
};

void RendererFrontend::drawVideoExport() {
  auto* gui = subs_.guiManager.get();
  if (!gui || !gui->videoExportVisible()) return;
  if (!videoExport_) videoExport_ = std::make_shared<VideoExportState>();
  auto& state = *videoExport_;
  const auto status = state.snapshot();
  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId))
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize({540.0f, 630.0f}, ImGuiCond_FirstUseEver);
  if (gui->consumeVideoExportFocus()) ImGui::SetNextWindowFocus();
  bool visible = true;
  if (ImGui::Begin(windowName, &visible)) {
    const bool available = video::VideoEncoder::backendAvailable();
    if (!available) ImGui::TextWrapped("Enable the optional FFmpeg encoder to export video.");
    ImGui::BeginDisabled(!available || status.running);
    ImGui::PushID("job");
    pathInput("Video export job (.json)", state.jobPath);
    ImGui::PopID();
    try {
      if (ImGui::Button("Browse jobs…")) {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        if (const auto path = ui::PickNativeVideoExportJobPath(owner)) state.loadJob(*path);
      }
      ImGui::SameLine();
      ImGui::BeginDisabled(state.jobPath.empty());
      const bool load = ImGui::Button("Load settings");
      ImGui::EndDisabled();
      if (load) state.loadJob(util::pathFromUtf8(state.jobPath));
    } catch (const std::exception& error) {
      state.formError = error.what();
    }

    ImGui::SeparatorText("Source");
    int source = static_cast<int>(state.draft.source);
    if (ImGui::Combo("Input", &source, "Render queue PNGs\0Recorded camera dataset\0Live robot RGB\0"))
      state.draft.source = static_cast<video::VideoExportSource>(source);
    const bool queue = state.draft.source == video::VideoExportSource::RenderQueue;
    const bool camera = state.draft.source == video::VideoExportSource::RecordedCamera;
    const bool live = state.draft.source == video::VideoExportSource::LiveRgb;
    ImGui::PushID("source");
    pathInput(queue ? "Render queue frame manifest" : camera ? "Calibrated dataset folder" : "Live snapshot path",
              state.inputPath);
    ImGui::PopID();
    if (live && !svc_.config.liveRobotSensorPath.empty() && ImGui::Button("Use current robot feed"))
      state.inputPath = util::pathToUtf8(svc_.config.liveRobotSensorPath);
    if (queue) ImGui::Checkbox("Source frames include editor overlays", &state.draft.includesUi);
    if (camera) {
      ImGui::Checkbox("Specify source tick time base", &state.explicitInputClock);
      if (state.explicitInputClock) rationalInput("Source seconds per tick", state.inputClock);
    }
    if (live) {
      auto& capacity = state.draft.liveQueueFrames;
      const std::uint32_t one = 1;
      ImGui::InputScalar("Live queue frames (1–8)", ImGuiDataType_U32, &capacity, &one);
      ImGui::InputScalar("Live frame limit", ImGuiDataType_U64, &state.draft.liveMaxFrames);
      ImGui::SetItemTooltip("Use zero to record until stopped.");
    }
    ImGui::Checkbox("Flip video vertically", &state.draft.flipVertical);
    ImGui::TextDisabled("%s", camera ? "Scene-linear RGB → display sRGB" : "Display sRGB input");

    ImGui::SeparatorText("Output");
    int encoding = static_cast<int>(state.draft.encoder.encoding);
    if (ImGui::Combo("Codec and container", &encoding, "H.264 / MP4\0FFV1 lossless / Matroska\0"))
      state.draft.encoder.encoding = static_cast<video::VideoEncoding>(encoding);
    const bool h264 = state.draft.encoder.encoding == video::VideoEncoding::H264Mp4;
    ImGui::PushID("output");
    pathInput(h264 ? "New video file (.mp4)" : "New video file (.mkv)", state.outputPath);
    ImGui::PopID();
    std::uint32_t size[]{state.draft.encoder.width, state.draft.encoder.height};
    if (ImGui::InputScalarN("Width and height", ImGuiDataType_U32, size, 2)) {
      state.draft.encoder.width = size[0];
      state.draft.encoder.height = size[1];
    }
    if (h264) {
      ImGui::InputScalar("Target bitrate (bits/s)", ImGuiDataType_U64, &state.draft.encoder.bitrateBitsPerSecond);
      drawEncoderHardware(state.draft.encoder.hardware);
    }
    int policy = state.variable ? 1 : 0;
    if (ImGui::Combo("Frame timing", &policy, "Constant frame rate\0Variable source timing\0")) state.variable = policy == 1;
    rationalInput("Output seconds per tick", state.draft.encoder.timeBase);
    if (state.variable) ImGui::InputScalar("Final duration (ticks)", ImGuiDataType_S64, &state.finalDuration);
    else rationalInput("Frames per second", state.frameRate);
    const bool codecAvailable = video::VideoEncoder::supportsEncoding(
        state.draft.encoder.encoding, state.draft.encoder.hardware);
    if (available && !codecAvailable)
      ImGui::TextWrapped("No encoder is available for this format with the current video backend settings.");
    ImGui::BeginDisabled(!codecAvailable || state.inputPath.empty() || state.outputPath.empty());
    if (ImGui::Button("Start export")) {
      state.formError.clear();
      try {
        state.start();
      } catch (const std::exception& error) {
        state.formError = error.what();
      }
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (status.running && ImGui::Button(live ? "Stop and finalize" : "Cancel export")) state.worker.request_stop();
    if (!state.formError.empty()) ImGui::TextWrapped("%s", state.formError.c_str());
    if (!status.message.empty()) ImGui::TextWrapped("%s%s", status.failed ? "Export failed. " : "", status.message.c_str());
    if (status.progress.framesWritten) ImGui::Text("Encoded frames  %llu", static_cast<unsigned long long>(status.progress.framesWritten));
    if (status.progress.encodeHardware)
      ImGui::TextWrapped("Encode  %s", video::videoHardwareLabel(*status.progress.encodeHardware).c_str());
    if (live && (status.running || status.progress.framesWritten)) {
      ImGui::Text("Queue drops  %llu   Missing source frames  %llu",
                  static_cast<unsigned long long>(status.progress.droppedQueueFrames),
                  static_cast<unsigned long long>(status.progress.missingSourceFrames));
    }
  }
  ImGui::End();
  if (!visible) gui->setVideoExportVisible(false);
}

} // namespace container::renderer

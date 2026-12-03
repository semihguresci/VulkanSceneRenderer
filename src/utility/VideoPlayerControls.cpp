#include "Container/utility/VideoPlayerControls.h"

#include "Container/media/VideoHardwareTelemetry.h"
#include "Container/utility/NativeModelPicker.h"
#include "Container/utility/Platform.h"

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <exception>
#include <format>
#include <limits>
#include <numbers>
#include <string_view>
#include <utility>

namespace container::ui {
namespace {

using Status = VideoPlayerStatus;

const char* statusLabel(Status status) {
  switch (status) {
    case Status::Idle: return "Open a local recording to begin.";
    case Status::Opening: return "Opening video";
    case Status::Paused: return "Paused";
    case Status::Playing: return "Playing";
    case Status::Seeking: return "Seeking";
    case Status::Ended: return "End of video";
    case Status::Failed: return "Video playback failed";
    case Status::Unavailable: return "Video decoding is unavailable in this build.";
  }
  return "";
}

std::optional<std::int64_t> parsePts(std::string_view input) {
  if (input.starts_with('+')) {
    input.remove_prefix(1);
    if (input.starts_with('-')) return std::nullopt;
  }
  if (input.empty()) return std::nullopt;
  std::int64_t value{};
  const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), value);
  if (error != std::errc{} || end != input.data() + input.size()) return std::nullopt;
  return value;
}

std::string readableTime(std::int64_t pts, const video::TimeBase& base) {
  if (base.numerator <= 0 || base.denominator <= 0) return "Unknown";
  const auto seconds = static_cast<long double>(pts) * base.numerator / base.denominator;
  const auto magnitude = std::abs(seconds);
  if (magnitude > 1e12L) return std::format("{:.4g} s", static_cast<double>(seconds));
  const auto ms = std::llround(magnitude * 1000);
  return std::format("{}{:02}:{:02}:{:02}.{:03}", seconds < 0 ? "-" : "",
                     ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
}

std::string ptsLabel(std::int64_t pts, const video::TimeBase& base) {
  return std::format("{} PTS  ·  {}", pts, readableTime(pts, base));
}

std::optional<std::int64_t> streamEnd(const video::VideoDescription& description) {
  if (!description.startPts || !description.durationPts || *description.durationPts < 0 ||
      *description.startPts > (std::numeric_limits<std::int64_t>::max)() - *description.durationPts) {
    return std::nullopt;
  }
  return *description.startPts + *description.durationPts;
}

const char* known(const std::string& value) {
  return value.empty() ? "Unknown" : value.c_str();
}

void drawStreamDetails(const video::VideoDescription& description) {
  if (!ImGui::CollapsingHeader("Stream details")) return;
  ImGui::TextWrapped("%u × %u  ·  %g° rotation", description.width, description.height,
                     static_cast<double>(description.rotationDegrees));
  ImGui::TextWrapped("Pixel format %s  ·  Matrix %s  ·  Range %s",
                     known(description.pixelFormat), known(description.colorMatrix), known(description.colorRange));
  ImGui::TextWrapped("Decode  %s", video::videoHardwareLabel(description.hardware).c_str());
  const auto& base = description.timeBase;
  ImGui::TextWrapped("Time base %lld/%lld s per tick",
                     static_cast<long long>(base.numerator), static_cast<long long>(base.denominator));
  if (description.startPts) {
    const auto start = ptsLabel(*description.startPts, base);
    ImGui::TextWrapped("Start  %s", start.c_str());
  } else {
    ImGui::TextUnformatted("Start time unknown");
  }
  if (description.durationPts && *description.durationPts >= 0) {
    const auto duration = readableTime(*description.durationPts, base);
    ImGui::TextWrapped("Duration  %s", duration.c_str());
    if (const auto end = streamEnd(description)) {
      const auto label = ptsLabel(*end, base);
      ImGui::TextWrapped("Stream end  %s", label.c_str());
    }
  } else {
    ImGui::TextUnformatted("Duration unknown");
  }
}

void drawFrame(const VideoPlayerView& view) {
  if (!view.textureId || !view.frameWidth || !view.frameHeight) return;
  const auto available = ImGui::GetContentRegionAvail();
  // Keep the preview in the visible upper part of a short dock. The remaining
  // height is available for playback controls before the panel needs to scroll.
  const auto previewHeight = (std::min)(available.y, ImGui::GetWindowHeight() * 0.42f);
  if (available.x <= 0 || previewHeight <= 0) return;

  // Display matrix angles are counterclockwise. ImGui's Y axis points down.
  const auto degrees = std::isfinite(view.frameRotationDegrees) ? view.frameRotationDegrees : 0.0;
  const auto radians = -std::remainder(degrees, 360.0) * std::numbers::pi / 180.0;
  const auto cosAngle = std::cos(radians);
  const auto sinAngle = std::sin(radians);
  const auto width = static_cast<double>(view.frameWidth);
  const auto height = static_cast<double>(view.frameHeight);
  const auto displayWidth = width * std::abs(cosAngle) + height * std::abs(sinAngle);
  const auto displayHeight = height * std::abs(cosAngle) + width * std::abs(sinAngle);
  const auto scale = (std::min)(available.x / displayWidth, previewHeight / displayHeight);
  const auto imageHeight = static_cast<float>(displayHeight * scale);
  const auto origin = ImGui::GetCursorScreenPos();
  const ImVec2 center{origin.x + available.x * 0.5f, origin.y + imageHeight * 0.5f};
  const auto rotate = [&](double x, double y) {
    return ImVec2{center.x + static_cast<float>((x * cosAngle - y * sinAngle) * scale),
                  center.y + static_cast<float>((x * sinAngle + y * cosAngle) * scale)};
  };
  ImGui::Dummy({available.x, imageHeight});
  ImGui::GetWindowDrawList()->AddImageQuad(static_cast<ImTextureID>(view.textureId),
      rotate(-width / 2, -height / 2), rotate(width / 2, -height / 2),
      rotate(width / 2, height / 2), rotate(-width / 2, height / 2));
}

} // namespace

void VideoPlayerControls::setView(VideoPlayerView view) {
  if (view.path != view_.path || (view.status == Status::Opening && view_.status != Status::Opening)) {
    seekInput_.clear();
    seekInitialized_ = false;
  }
  if (!seekInitialized_ && view.currentPts) {
    seekInput_ = std::to_string(*view.currentPts);
    seekInitialized_ = true;
  }
  view_ = std::move(view);
}

void VideoPlayerControls::setVisible(bool visible) {
  if (visible_ == visible) return;
  visible_ = visible;
  focus_ = visible;
  if (!visible) request_ = VideoPlayerRequest{.action = VideoPlayerAction::Close};
}

void VideoPlayerControls::open(std::filesystem::path path) {
  if (path.empty()) return;
  pathInput_ = util::pathToUtf8(path);
  inputError_.clear();
  setVisible(true);
  focus_ = true;
  request_ = VideoPlayerRequest{.action = VideoPlayerAction::Open, .path = std::move(path)};
}

std::optional<VideoPlayerRequest> VideoPlayerControls::consumeRequest() {
  return std::exchange(request_, std::nullopt);
}

void VideoPlayerControls::draw() {
  if (!visible_) return;
  if (const auto* settings = ImGui::FindWindowSettingsByID(ImHashStr("Scene Controls"));
      settings && settings->DockId && ImGui::DockBuilderGetNode(settings->DockId)) {
    ImGui::SetNextWindowDockID(settings->DockId, ImGuiCond_FirstUseEver);
  }
  const auto scale = ImGui::GetStyle().FontScaleDpi;
  const auto work = ImGui::GetMainViewport()->WorkSize;
  ImGui::SetNextWindowSize({(std::min)(480.f * scale, work.x), (std::min)(540.f * scale, work.y)},
                          ImGuiCond_FirstUseEver);
  if (std::exchange(focus_, false)) ImGui::SetNextWindowFocus();
  bool opened = visible_;
  if (ImGui::Begin(kVideoReviewWindow, &opened)) {
    drawFrame(view_);

    ImGui::BeginDisabled(view_.status == Status::Unavailable);
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool submitted = ImGui::InputTextWithHint("##VideoPath", "Local video path", &pathInput_,
                                                   ImGuiInputTextFlags_EnterReturnsTrue);
    if (ImGui::Button("Browse…")) {
      try {
        auto* owner = static_cast<GLFWwindow*>(ImGui::GetMainViewport()->PlatformHandle);
        if (auto path = PickNativeVideoPath(owner)) open(std::move(*path));
      } catch (const std::exception& error) {
        inputError_ = error.what();
      }
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(pathInput_.empty());
    if (ImGui::Button("Open video") || submitted) {
      try {
        open(util::pathFromUtf8(pathInput_));
      } catch (const std::exception& error) {
        inputError_ = error.what();
      }
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();

    if (!inputError_.empty()) ImGui::TextWrapped("%s", inputError_.c_str());
    if (!view_.path.empty()) {
      const auto name = util::pathToUtf8(view_.path.filename());
      const auto fullPath = util::pathToUtf8(view_.path);
      ImGui::SeparatorText(name.c_str());
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) ImGui::SetTooltip("%s", fullPath.c_str());
    }
    if (view_.description)
      ImGui::TextDisabled("%s  ·  %s", known(view_.description->container), known(view_.description->codec));
    ImGui::TextUnformatted(statusLabel(view_.status));
    if (!view_.message.empty()) ImGui::TextWrapped("%s", view_.message.c_str());
    if (view_.description && view_.currentPts) {
      const auto current = ptsLabel(*view_.currentPts, view_.description->timeBase);
      ImGui::TextWrapped("Presented  %s", current.c_str());
      if (view_.requestedPts && view_.requestedPts != view_.currentPts)
        ImGui::TextWrapped("Requested  %lld PTS", static_cast<long long>(*view_.requestedPts));
    }

    if (view_.description) {
      const bool ready = view_.status == Status::Paused || view_.status == Status::Playing || view_.status == Status::Ended;
      ImGui::BeginDisabled(!ready);
      if (ImGui::Button(view_.status == Status::Playing ? "Pause###VideoPlay" : "Play###VideoPlay"))
        request_ = VideoPlayerRequest{.action = VideoPlayerAction::TogglePlayback};
      ImGui::SameLine();
      ImGui::BeginDisabled(view_.status == Status::Playing || view_.status == Status::Ended);
      if (ImGui::Button("Next frame")) request_ = VideoPlayerRequest{.action = VideoPlayerAction::StepForward};
      ImGui::EndDisabled();
      ImGui::TextUnformatted("Seek PTS");
      ImGui::SetNextItemWidth(-FLT_MIN);
      const bool seekSubmitted = ImGui::InputTextWithHint("##VideoSeekPts", "Signed integer", &seekInput_,
                                                         ImGuiInputTextFlags_EnterReturnsTrue);
      const auto pts = parsePts(seekInput_);
      ImGui::BeginDisabled(!pts);
      if ((ImGui::Button("Seek") || seekSubmitted) && pts) {
        inputError_.clear();
        request_ = VideoPlayerRequest{.action = VideoPlayerAction::SeekPts, .pts = *pts};
      }
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      if (!seekInput_.empty() && !pts) ImGui::TextDisabled("Enter a signed 64-bit presentation timestamp.");
      const auto& description = *view_.description;
      if (const auto end = streamEnd(description)) {
        const auto start = readableTime(*description.startPts, description.timeBase);
        const auto finish = readableTime(*end, description.timeBase);
        ImGui::TextWrapped("Stream time  %s to %s", start.c_str(), finish.c_str());
      }
      drawStreamDetails(*view_.description);
    }
  }
  ImGui::End();
  if (!opened) setVisible(false);
}

} // namespace container::ui

#pragma once

#include "Container/media/VideoPlayback.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace container::ui {

inline constexpr char kVideoReviewWindow[] = "Video review";

enum class VideoPlayerAction { Open, TogglePlayback, StepForward, SeekPts, Close };

struct VideoPlayerRequest {
  VideoPlayerAction action{};
  std::filesystem::path path;
  std::int64_t pts{};
};

using VideoPlayerStatus = video::PlaybackStatus;

struct VideoPlayerView {
  VideoPlayerStatus status{VideoPlayerStatus::Idle};
  std::filesystem::path path;
  std::optional<video::VideoDescription> description;
  std::optional<std::int64_t> currentPts, requestedPts;
  std::uint64_t textureId{};
  std::uint32_t frameWidth{}, frameHeight{};
  // The borrowed texture remains in its coded orientation.
  double frameRotationDegrees{};
  std::string message;
  double frameDisplayAspectRatio{};
};

// Draws an owner-thread snapshot and emits local intents. The renderer owns
// the decoder, playback clock and lifetime of the borrowed texture ID.
class VideoPlayerControls {
public:
  void setView(VideoPlayerView view);
  void setVisible(bool visible);
  [[nodiscard]] bool visible() const noexcept { return visible_; }
  void open(std::filesystem::path path);
  [[nodiscard]] std::optional<VideoPlayerRequest> consumeRequest();
  void draw();

private:
  VideoPlayerView view_;
  std::optional<VideoPlayerRequest> request_;
  std::string pathInput_, seekInput_, inputError_;
  bool visible_{}, focus_{}, seekInitialized_{};
};

} // namespace container::ui

#pragma once

#include "Container/media/VideoDecoder.h"

#include <memory>

namespace container::video {

enum class PlaybackStatus { Idle, Opening, Paused, Playing, Seeking, Ended, Failed, Unavailable };

struct VideoPlaybackPosition {
  int64_t framePts{};
  uint64_t nanosecondsAfterFrame{};
};

struct PlaybackSnapshot {
  PlaybackStatus status{PlaybackStatus::Idle};
  std::filesystem::path path;
  std::optional<VideoDescription> description;
  std::shared_ptr<const VideoFrame> frame;
  std::optional<int64_t> requestedPts;
  // Frozen at Pause, or sampled from the clock on request while playing.
  std::optional<VideoPlaybackPosition> playbackPosition;
  uint64_t frameSerial{};
  std::string message;
  double speed{1.0};
};

// A single worker owns the decoder and the media clock. Consumers receive the
// latest immutable frame, with one additional frame held for timed playback.
class VideoPlayback {
public:
  explicit VideoPlayback(bool limitPreview = false);
  ~VideoPlayback();
  VideoPlayback(const VideoPlayback&) = delete;
  VideoPlayback& operator=(const VideoPlayback&) = delete;

  void open(std::filesystem::path path);
  void togglePlayback();
  void stepBackward();
  void stepForward();
  void setSpeed(double speed);
  // Decode the covering frame at pts. Play also honors an optional sub-tick
  // offset from a finer-grained timeline. Returns whether the seek was queued.
  bool seek(int64_t pts, uint64_t nanosecondsAfterPts = 0);
  void close();
  [[nodiscard]] PlaybackSnapshot snapshot(bool samplePlayingPosition = false) const;

private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video

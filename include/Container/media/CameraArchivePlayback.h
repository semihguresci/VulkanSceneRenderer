#pragma once

#include "Container/media/CameraSessionReader.h"
#include "Container/media/VideoPlayback.h"

namespace container::video {

struct CameraArchivePlaybackSnapshot {
  PlaybackStatus status{PlaybackStatus::Idle};
  CameraTimelineStatus availability{CameraTimelineStatus::Empty};
  std::shared_ptr<const VideoFrame> frame;
  std::optional<CameraSessionFrameRef> index;
  std::optional<int64_t> requestedSessionNs, requestedMediaNs;
  // Independent media clock at Pause or natural end, or sampled while playing.
  std::optional<int64_t> playbackMediaNs;
  uint64_t frameSerial{};
  double speed{1.0};
  std::string message;
  bool canTogglePlayback{};
};

// A worker owns each tile's decoder. The catalog is shared, immutable, and
// should be opened by the caller off the UI thread.
class CameraArchivePlayback {
 public:
  CameraArchivePlayback();
  ~CameraArchivePlayback();
  CameraArchivePlayback(const CameraArchivePlayback&) = delete;
  CameraArchivePlayback& operator=(const CameraArchivePlayback&) = delete;

  void open(std::shared_ptr<const CameraSessionReader> catalog, std::size_t trackIndex);
  void seek(int64_t sessionNanoseconds);
  void follow(int64_t sessionNanoseconds);
  void seekMedia(int64_t mediaNanoseconds, bool holdLastFrameAtEnd = false);
  void seekFrame(std::size_t index);
  void stepBackward();
  void stepForward();
  void togglePlayback();
  void setSpeed(double speed);
  void close();
  [[nodiscard]] CameraArchivePlaybackSnapshot snapshot(bool samplePlayingPosition = false) const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video

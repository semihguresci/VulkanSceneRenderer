#pragma once

#include "Container/media/VideoExport.h"

#include <memory>
#include <vector>

namespace container::video {

struct VideoSourceFrame {
  std::uint64_t tick{}, frameIndex{};
  std::uint32_t width{}, height{};
  std::vector<std::uint8_t> rgba;
  std::optional<double> angleDegrees;
  std::optional<std::uint32_t> cameraNode;
};

struct VideoSourceStatus {
  TimeBase timeBase;
  std::string session, robotId, sourceNamespace;
  std::uint64_t droppedQueueFrames{}, missingSourceFrames{};
  std::string stopReason;
};

class VideoFrameSource {
 public:
  virtual ~VideoFrameSource() = default;
  [[nodiscard]] virtual std::optional<VideoSourceFrame> next(const std::function<bool()>& stop) = 0;
  [[nodiscard]] virtual VideoSourceStatus status() const = 0;
};

[[nodiscard]] std::unique_ptr<VideoFrameSource> makeVideoFrameSource(const VideoExportJob& job,
                                                                   const std::function<bool()>& stop);

} // namespace container::video

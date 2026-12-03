#pragma once

#include "Container/media/VideoEncoder.h"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace container::video {

enum class VideoExportSource { RenderQueue, RecordedCamera, LiveRgb };

struct VideoExportJob {
  VideoExportSource source{VideoExportSource::RenderQueue};
  std::filesystem::path input, output;
  VideoEncoderSettings encoder;
  std::optional<TimeBase> sourceTimeBase;
  std::int64_t finalDurationPts{};
  std::uint64_t liveMaxFrames{};
  std::uint32_t liveQueueFrames{4};
  bool includesUi{}, flipVertical{};
};

struct VideoExportProgress {
  std::uint64_t framesWritten{}, droppedQueueFrames{}, missingSourceFrames{};
  std::string stopReason;
  std::optional<VideoHardwareInfo> encodeHardware;
};

[[nodiscard]] VideoExportJob readVideoExportJob(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path videoExportReceiptPath(std::filesystem::path movie);

// Offline cancellation discards the staged output. A live stop drains its
// accepted frames and finalizes when at least one frame was received.
// The stop predicate must support concurrent calls while reading live RGB.
[[nodiscard]] VideoExportProgress runVideoExport(
    const VideoExportJob& job, const std::function<bool()>& stop = {},
    const std::function<void(const VideoExportProgress&)>& progress = {});

} // namespace container::video

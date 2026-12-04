#pragma once

#include "Container/media/VideoHardware.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace container::video {

struct TimeBase {
  int32_t numerator{1}, denominator{1};
  [[nodiscard]] double seconds(int64_t pts) const noexcept;
};

struct VideoDescription {
  std::string container, codec;
  uint32_t width{}, height{};
  TimeBase timeBase;
  std::optional<int64_t> startPts, durationPts;
  double rotationDegrees{};
  std::string pixelFormat, colorMatrix, colorRange;
  VideoHardwareInfo hardware;
};

struct VideoFrame {
  int64_t pts{};
  std::optional<int64_t> durationPts;
  uint32_t width{}, height{};
  // Counterclockwise display rotation. RGBA remains in top-left coded order.
  double rotationDegrees{};
  std::string pixelFormat, colorMatrix, colorRange;
  std::vector<uint8_t> rgba;
  VideoHardwareInfo hardware;
  // Display width / height before rotation, independent of preview size. Zero means unknown.
  double displayAspectRatio{};
};

// One worker owns a decoder. PTS and duration use the stream's exact time base.
class VideoDecoder {
 public:
  explicit VideoDecoder(const std::filesystem::path& path, std::stop_token stop = {},
                        std::optional<VideoHardwareOptions> hardware = std::nullopt);
  ~VideoDecoder();
  VideoDecoder(const VideoDecoder&) = delete;
  VideoDecoder& operator=(const VideoDecoder&) = delete;

  [[nodiscard]] const VideoDescription& description() const noexcept;
  [[nodiscard]] std::optional<VideoFrame> next(std::stop_token stop = {});
  // Return the frame at or before pts, clamped to the first/last frame.
  // next() resumes at the following decoded presentation frame.
  [[nodiscard]] std::optional<VideoFrame> seek(int64_t pts, std::stop_token stop = {});
  [[nodiscard]] static bool backendAvailable() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video

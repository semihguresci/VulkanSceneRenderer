#pragma once

#include "Container/media/VideoDecoder.h"
#include "Container/media/VideoHardware.h"
#include "Container/media/VideoSampleAspectRatio.h"

#include <optional>
#include <span>
#include <stdexcept>

namespace container::video {

enum class VideoEncoding { H264Mp4, Ffv1Matroska };

struct VideoEncoderSettings {
  uint32_t width{}, height{};
  TimeBase timeBase{};
  // Frames per second as a rational. An absent value selects variable duration.
  std::optional<TimeBase> frameRate;
  VideoEncoding encoding{VideoEncoding::H264Mp4};
  // Advisory H.264 target. Frames are always retained. FFV1 ignores this value.
  uint64_t bitrateBitsPerSecond{4'000'000};
  uint64_t maxOutputBytes{32ull * 1024 * 1024 * 1024};
  // An absent override uses the configured encoding preference.
  std::optional<VideoHardwareOptions> hardware;
  // Pixel width / height. An absent value uses square pixels.
  std::optional<VideoSampleAspectRatio> sampleAspectRatio;
};

struct VideoEncoderTimestamp {
  int64_t pts{}, durationPts{};
};

// Failure after encoder setup. The message describes the operation without including output paths.
class VideoEncodeFailure : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

// Reuses one Vulkan device or a confirmed unsupported profile across segments
// on a single track. The encoder owns the codec session and frame pool for each segment.
class VideoEncoderDevice {
 public:
  VideoEncoderDevice();
  ~VideoEncoderDevice();
  void reset() noexcept;

 private:
  friend class VideoEncoder;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// A single owner writes a new temporary file. The caller publishes the file
// after finish() succeeds. Abandoning an unfinished encoder removes its stage.
class VideoEncoder {
 public:
  VideoEncoder(const std::filesystem::path& stagedOutput, const VideoEncoderSettings& settings,
               VideoEncoderDevice* checkpointDevice = nullptr);
  ~VideoEncoder();
  VideoEncoder(const VideoEncoder&) = delete;
  VideoEncoder& operator=(const VideoEncoder&) = delete;

  [[nodiscard]] TimeBase outputTimeBase() const noexcept;
  [[nodiscard]] const VideoHardwareInfo& hardware() const noexcept;
  // Pixels are tightly packed top-left display sRGB RGBA8. Alpha is discarded.
  // Timestamps are contiguous, start at zero and use settings.timeBase.
  // Return the exact PTS and duration in the muxer's actual time base.
  [[nodiscard]] VideoEncoderTimestamp append(std::span<const uint8_t> rgba, int64_t pts, int64_t durationPts);
  void finish();

  [[nodiscard]] static bool backendAvailable() noexcept;
  [[nodiscard]] static bool supportsEncoding(VideoEncoding encoding) noexcept;
  [[nodiscard]] static bool supportsEncoding(
      VideoEncoding encoding,
      const std::optional<VideoHardwareOptions>& hardware) noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace container::video

#pragma once

#include "Container/media/VideoHardware.h"

#include <memory>
#include <vector>

extern "C" {
#include <libavcodec/codec_id.h>
#include <libavutil/hwcontext.h>
}

namespace container::video {

struct AvBufferDeleter {
  void operator()(AVBufferRef* reference) const noexcept { av_buffer_unref(&reference); }
};
using AvBufferRefPtr = std::unique_ptr<AVBufferRef, AvBufferDeleter>;

struct HardwareDevice {
  AvBufferRefPtr reference;
  std::string name;
  std::string reason;
  std::string vulkanDeviceUuid;
};

[[nodiscard]] std::vector<VideoHardwareBackend> hardwareCandidates(const VideoHardwareOptions& options);
[[nodiscard]] HardwareDevice openHardwareDevice(VideoHardwareBackend backend, const VideoHardwareOptions& options);
[[nodiscard]] std::string describeHardwareVideoFailure(VideoHardwareBackend backend, std::string_view device,
    std::string_view operation, int ffmpegResult = 0);

struct HardwareVideoProfile {
  AVCodecID codec{AV_CODEC_ID_NONE};
  int profile{}; // FFmpeg profile number, -99 for unknown.
  int level{}; // FFmpeg H.264 level_idc, nonpositive when unknown or unset.
  AVPixelFormat pixelFormat{AV_PIX_FMT_NONE};
  uint32_t width{}, height{};
  bool interlaced{};

  bool operator==(const HardwareVideoProfile&) const = default;
};

struct HardwareVideoProfileCheck {
  std::string reason;
  bool definitive{}; // The query established an unsupported capability.
  bool profileSpecific{}; // The device can be reconsidered for a different stream profile.
};

// An empty reason means the Vulkan queue and profile are supported. A codec's own
// initialization still verifies the actual stream parameters. CUDA codecs
// query capabilities through libavcodec and do not use Vulkan's profile API.
[[nodiscard]] HardwareVideoProfileCheck checkHardwareVideoProfile(const HardwareDevice& device,
    VideoHardwareDirection direction, const HardwareVideoProfile& profile);
[[nodiscard]] std::string configureVulkanDecodeImageFlags(AVHWFramesContext& frames);
[[nodiscard]] std::string configureVulkanH264EncodeFrames(AVHWFramesContext& frames, int profile);

} // namespace container::video

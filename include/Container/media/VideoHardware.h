#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace container::video {

enum class VideoHardwareBackend { Software, Auto, Vulkan, Cuda };
enum class VideoHardwareDirection { Decode, Encode };

struct VideoHardwareOptions {
  VideoHardwareBackend backend{VideoHardwareBackend::Software};
  std::string device;
  std::string configurationError;
};

struct VideoHardwareInfo {
  VideoHardwareBackend backend{VideoHardwareBackend::Software};
  std::string device, reason;
  uint32_t surfaceLimit{};
  // Physical Vulkan adapter identified during this operation, including a rejected probe.
  std::string vulkanDeviceUuid;

  bool operator==(const VideoHardwareInfo&) const = default;
};

// Software remains the default. Each direction reads its own optional backend
// and device ordinal. Invalid preferences return software with a diagnostic.
[[nodiscard]] VideoHardwareOptions configuredVideoHardware(VideoHardwareDirection direction);
[[nodiscard]] std::string_view videoHardwareBackendName(VideoHardwareBackend backend) noexcept;

} // namespace container::video

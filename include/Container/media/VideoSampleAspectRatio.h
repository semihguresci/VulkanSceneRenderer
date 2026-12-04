#pragma once

#include <cstdint>

namespace container::video {

// Width / height of one coded sample. Unspecified source metadata uses square pixels.
struct VideoSampleAspectRatio {
  std::int32_t numerator{1}, denominator{1};
  bool operator==(const VideoSampleAspectRatio&) const = default;

  [[nodiscard]] double displayAspect(std::uint32_t width, std::uint32_t height) const noexcept {
    return static_cast<double>(width) / height * (static_cast<double>(numerator) / denominator);
  }
};

} // namespace container::video

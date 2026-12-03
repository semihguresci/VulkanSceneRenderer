#pragma once

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

namespace container::video {

// Keep camera workspace previews bounded without changing small recordings,
// original coded metadata, or the aspect ratio of displayed color frames.
inline void limitCameraPreview(std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
  if (!width || !height || rgba.size() % 4 || rgba.size() / 4 != std::uint64_t(width) * height)
    throw std::runtime_error("Invalid camera pixel buffer.");
  constexpr std::uint32_t maxWidth = 1280, maxHeight = 720;
  if (width <= maxWidth && height <= maxHeight) return;
  const auto scale = std::min(double(maxWidth) / width, double(maxHeight) / height);
  const auto previewWidth = std::max(1u, static_cast<std::uint32_t>(width * scale));
  const auto previewHeight = std::max(1u, static_cast<std::uint32_t>(height * scale));
  std::vector<std::uint8_t> pixels(std::size_t(previewWidth) * previewHeight * 4);
  for (std::uint32_t y = 0; y < previewHeight; ++y) {
    const auto sourceY = (std::uint64_t(y) * height + height / 2) / previewHeight;
    for (std::uint32_t x = 0; x < previewWidth; ++x) {
      const auto sourceX = (std::uint64_t(x) * width + width / 2) / previewWidth;
      const auto source = (sourceY * width + sourceX) * 4;
      const auto dest = (std::size_t(y) * previewWidth + x) * 4;
      std::copy_n(rgba.data() + source, 4, pixels.data() + dest);
    }
  }
  width = previewWidth;
  height = previewHeight;
  rgba = std::move(pixels);
}

} // namespace container::video

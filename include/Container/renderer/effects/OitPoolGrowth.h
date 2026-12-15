#pragma once

#include <algorithm>
#include <cstdint>

namespace container::renderer {

// The current pool is included in heap usage. Each additional node must
// fit in every frame's buffer, including the final partial allocation.
[[nodiscard]] constexpr uint32_t oitPoolGrowthLimit(
    uint32_t current, uint32_t deviceLimit, uint64_t availableBytes,
    uint64_t frameCount, uint64_t nodeBytes) noexcept {
  if (!frameCount || !nodeBytes || current >= deviceLimit)
    return std::min(current, deviceLimit);
  const auto extra = availableBytes / frameCount / nodeBytes;
  return current + static_cast<uint32_t>(std::min<uint64_t>(extra, deviceLimit - current));
}

} // namespace container::renderer

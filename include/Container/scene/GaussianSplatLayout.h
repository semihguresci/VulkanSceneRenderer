#pragma once

#include "Container/scene/GaussianSplatAsset.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace container::scene {

// Each field contributes to two independently allocated buffers. Keep all
// offsets representable in the host spans used to pack and stage each upload.
struct GaussianSplatBufferLayout {
  static constexpr size_t splatStride = gaussianSplatGpuBytesPerPoint(0);
  size_t splatBytes{};
  size_t appearanceBytes{};

  void append(size_t count, uint32_t coefficients, bool relightable, uint64_t maxBufferBytes) {
    if (coefficients != 1 && coefficients != 4 && coefficients != 9 && coefficients != 16)
      throw std::invalid_argument("Invalid Gaussian spherical harmonic coefficient count");
    const auto limit = std::min<uint64_t>(maxBufferBytes, std::numeric_limits<std::ptrdiff_t>::max());
    const auto appearanceStride = gaussianSplatGpuBytesPerPoint(coefficients, relightable) - splatStride;
    if (splatBytes > limit || appearanceBytes > limit ||
        count > (limit - splatBytes) / splatStride || count > (limit - appearanceBytes) / appearanceStride)
      throw std::runtime_error("Gaussian splat buffers exceed the device or host buffer size limit");
    splatBytes += count * splatStride;
    appearanceBytes += count * appearanceStride;
  }
};

// Rebase both device pointers at draw boundaries. A draw must keep its
// instance indices and shader offsets in range even on very large buffers.
[[nodiscard]] constexpr uint32_t gaussianSplatDrawCapacity(uint32_t coefficients, bool relightable,
                                                          uint32_t storageRange) noexcept {
  constexpr auto stride = GaussianSplatBufferLayout::splatStride;
  const auto appearanceStride = gaussianSplatGpuBytesPerPoint(coefficients, relightable) - stride;
  const auto range = std::min<uint32_t>(storageRange, std::numeric_limits<int32_t>::max());
  return static_cast<uint32_t>(range / std::max(stride, appearanceStride));
}

// UINT32_MAX enables fast OIT reservations everywhere. Zero leaves every
// fragment on the saturating allocator. Otherwise each triangle gets a
// stripeCount-wide window of this many rows around its projected center.
[[nodiscard]] constexpr uint32_t gaussianSplatOitRows(uint64_t splats, uint32_t width, uint32_t height,
                                                      uint32_t samples, uint32_t stripeCount) noexcept {
  if (!splats || !width || !height || !samples || samples > 64 || stripeCount < 2)
    return 0;
  constexpr uint64_t maxCounter = std::numeric_limits<uint32_t>::max();
  // AllocateOitNode can only increment a counter up to this ordinal, even
  // when its compare-exchanges interleave with fast atomic additions.
  const uint64_t maxPreviousOrdinal = maxCounter / stripeCount + 2;
  const uint64_t perSplat = (maxCounter - maxPreviousOrdinal) / samples / splats;
  const uint64_t fullRows = (uint64_t{width} + stripeCount - 1) / stripeCount;
  if (perSplat >= fullRows * height)
    return std::numeric_limits<uint32_t>::max();
  // Each window contributes at most one pixel per stripe per row. Budget
  // both strip triangles separately so even differing flat origins are safe.
  return static_cast<uint32_t>(std::min<uint64_t>(height, perSplat / 2));
}

} // namespace container::scene

#pragma once

#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <limits>

namespace container::material {

inline constexpr uint32_t kDefaultGltfTextureMemoryMiB = 0;

// Zero opts out of aggregate throttling. This is a subtraction counter, never
// an allocation size. The per-image decoder and Vulkan still check each request.
[[nodiscard]] constexpr uint64_t GltfTextureMemoryBytes(uint32_t mebibytes) noexcept {
  return mebibytes ? uint64_t{mebibytes} << 20 : std::numeric_limits<uint64_t>::max();
}

[[nodiscard]] inline uint32_t ParseGltfTextureMemoryMiB(std::string_view value) {
  if (value.empty())
    throw std::invalid_argument("--texture-memory-mb must be an unsigned 32-bit integer in MiB");
  uint32_t mebibytes{};
  const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), mebibytes);
  if (error != std::errc{} || end != value.data() + value.size())
    throw std::invalid_argument("--texture-memory-mb must be an unsigned 32-bit integer in MiB");
  return mebibytes;
}

} // namespace container::material

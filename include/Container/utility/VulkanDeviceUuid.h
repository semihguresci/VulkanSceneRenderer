#pragma once

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

namespace container::gpu {

[[nodiscard]] inline std::string formatPhysicalDeviceUuid(const std::uint8_t (&bytes)[VK_UUID_SIZE]) {
  if (std::ranges::all_of(bytes, [](std::uint8_t byte) { return byte == 0; })) return {};

  constexpr char hex[] = "0123456789abcdef";
  std::string uuid;
  uuid.reserve(36);
  for (std::size_t i = 0; i < VK_UUID_SIZE; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) uuid.push_back('-');
    uuid.push_back(hex[bytes[i] >> 4]);
    uuid.push_back(hex[bytes[i] & 0xf]);
  }
  return uuid;
}

} // namespace container::gpu

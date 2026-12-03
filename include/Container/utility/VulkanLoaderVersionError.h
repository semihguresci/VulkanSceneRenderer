#pragma once

#include <cstdint>
#include <optional>
#include <stdexcept>

namespace container::gpu {

class VulkanLoaderVersionError final : public std::runtime_error {
 public:
  VulkanLoaderVersionError(std::uint32_t required, std::optional<std::uint32_t> detected)
      : std::runtime_error(detected ? "Vulkan 1.4 loader required; update the Vulkan runtime"
                                    : "Could not query the Vulkan loader API version"),
        required_(required), detected_(detected) {}

  [[nodiscard]] std::uint32_t requiredApiVersion() const noexcept { return required_; }
  [[nodiscard]] std::optional<std::uint32_t> detectedApiVersion() const noexcept { return detected_; }

 private:
  std::uint32_t required_;
  std::optional<std::uint32_t> detected_;
};

} // namespace container::gpu

#pragma once

#include <cmath>
#include <cstdint>
#include <numbers>

namespace container::video {

struct VideoDisplayGeometry {
  double width{}, height{};
  // Counterclockwise in a Y-up coordinate system.
  double radians{}, cosine{}, sine{};

  [[nodiscard]] double boundsWidth() const noexcept {
    return width * std::abs(cosine) + height * std::abs(sine);
  }

  [[nodiscard]] double boundsHeight() const noexcept {
    return height * std::abs(cosine) + width * std::abs(sine);
  }
};

[[nodiscard]] inline VideoDisplayGeometry videoDisplayGeometry(
    std::uint32_t width, std::uint32_t height, double displayAspectRatio, double degrees) noexcept {
  const auto displayWidth = displayAspectRatio * height;
  const auto angle = std::isfinite(degrees) ? std::remainder(degrees, 360.0) * std::numbers::pi / 180.0 : 0.0;
  return {std::isfinite(displayWidth) && displayWidth > 0.0 ? displayWidth : static_cast<double>(width),
          static_cast<double>(height), angle, std::cos(angle), std::sin(angle)};
}

} // namespace container::video

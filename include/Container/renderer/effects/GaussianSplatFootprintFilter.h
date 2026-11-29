#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace container::renderer {

enum class GaussianSplatFootprintFilter : uint32_t { Off = 0, Pixel = 1 };

[[nodiscard]] constexpr std::optional<GaussianSplatFootprintFilter>
parseGaussianSplatFootprintFilter(std::string_view name) {
  if (name == "off") return GaussianSplatFootprintFilter::Off;
  if (name == "pixel") return GaussianSplatFootprintFilter::Pixel;
  return std::nullopt;
}

[[nodiscard]] constexpr std::string_view
gaussianSplatFootprintFilterName(GaussianSplatFootprintFilter filter) {
  return filter == GaussianSplatFootprintFilter::Pixel ? "pixel" : "off";
}

} // namespace container::renderer

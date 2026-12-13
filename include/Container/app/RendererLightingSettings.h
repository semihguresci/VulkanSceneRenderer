#pragma once

#include "Container/renderer/lighting/RendererLightingSettings.h"

#include <stdexcept>
#include <string>
#include <string_view>

namespace container::app {

using renderer::RendererLightingSetting;
using renderer::RendererLightingSettingMetadata;
using renderer::kRendererLightingSettings;
using renderer::rendererLightingSetting;
using renderer::validRendererLightingValue;
using renderer::clampRendererLightingValue;

[[nodiscard]] inline float parseRendererLightingValue(
    RendererLightingSetting setting, std::string_view text) {
  const auto& metadata = rendererLightingSetting(setting);
  // Validate the authored double before narrowing. Otherwise an out-of-range
  // CLI value such as 16.0000001 could round into the accepted float endpoint.
  try {
    size_t consumed{};
    const double value = std::stod(std::string(text), &consumed);
    if (consumed == text.size() && validRendererLightingValue(setting, value))
      return static_cast<float>(value);
  } catch (const std::exception&) {
  }
  throw std::invalid_argument(std::string(metadata.cliOption.empty() ? metadata.name : metadata.cliOption) +
      " must be a finite number in its supported range");
}

} // namespace container::app

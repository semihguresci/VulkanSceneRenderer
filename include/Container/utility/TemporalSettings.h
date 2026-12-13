#pragma once

#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace container::temporal {

struct Settings {
  bool enabled{false};
  float historyWeight{0.9f};
  float depthAbsoluteTolerance{0.02f};
  float depthRelativeTolerance{0.01f};
  float varianceGamma{1.25f};
  uint32_t jitterSeed{0};
};

inline void validateSettings(const Settings &settings, uint32_t samples) {
  if (settings.enabled && samples != 1)
    throw std::invalid_argument(
        "TAA requires --msaa 1; disable TAA to use MSAA");
  if (!std::isfinite(settings.historyWeight) || settings.historyWeight < 0.0f ||
      settings.historyWeight > 0.98f ||
      !std::isfinite(settings.varianceGamma) || settings.varianceGamma < 0.5f ||
      settings.varianceGamma > 4.0f ||
      !std::isfinite(settings.depthAbsoluteTolerance) ||
      settings.depthAbsoluteTolerance < 0.0f ||
      settings.depthAbsoluteTolerance > 1000.0f ||
      !std::isfinite(settings.depthRelativeTolerance) ||
      settings.depthRelativeTolerance < 0.0f ||
      settings.depthRelativeTolerance > 1.0f)
    throw std::invalid_argument(
        "Invalid TAA settings: history weight [0,0.98], variance gamma "
        "[0.5,4], absolute depth tolerance [0,1000], relative depth tolerance "
        "[0,1]");
}

}  // namespace container::temporal

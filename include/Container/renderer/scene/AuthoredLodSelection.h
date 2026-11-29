#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace container::renderer {

// Coverage thresholds descend from the authored root to the coarsest tier.
// For geometry the index just past the end denotes the authored cull range.
[[nodiscard]] inline uint32_t selectAuthoredLodTier(
    std::span<const float> minimumCoverage, float coverage, uint32_t previous,
    bool allowCull) {
  if (minimumCoverage.empty() || !std::isfinite(coverage)) {
    return 0;
  }

  const auto last = static_cast<uint32_t>(minimumCoverage.size()) - (allowCull ? 0u : 1u);
  if (previous > last) {
    uint32_t tier = 0;
    while (tier < last && coverage < minimumCoverage[tier]) {
      ++tier;
    }
    return tier;
  }

  // Enter and leave a tier at different thresholds to avoid alternating
  // geometry or materials while the camera moves near a boundary.
  uint32_t tier = previous;
  while (tier > 0 && coverage >= std::min(1.0f, 1.1f * minimumCoverage[tier - 1])) {
    --tier;
  }
  while (tier < last && coverage < 0.9f * minimumCoverage[tier]) {
    ++tier;
  }
  return tier;
}

}  // namespace container::renderer

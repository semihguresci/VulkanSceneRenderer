#pragma once

#include "Container/renderer/bim/BimHardClash.h"

namespace container::renderer {

// Only distinct cross-group elements participate. A gap meets the limit when
// its surface distance is greater than or equal to max(0, threshold - tolerance).
// A qualifying gap within tolerance is contact; positive-volume interference
// between verified solids is penetration. Both report zero free gap while
// retaining the closest surface points, even for containment.
[[nodiscard]] BimHardClashResult FindBimClearanceViolations(
    std::span<const BimHardClashElement>, double thresholdWorld, double toleranceWorld,
    std::stop_token stop = {}, const BimHardClashLimits& limits = {});

}  // namespace container::renderer

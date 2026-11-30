#pragma once

#include "Container/utility/SurveyDeviation.h"

#include <stop_token>
#include <string_view>
#include <vector>

namespace container::geometry::ifc {
struct IfcFederationSource;
}

namespace container::util {

struct IfcSurveySurface {
  std::vector<SurveyDeviationOccurrence> occurrences;
  std::vector<SurveyDeviationTriangle> triangles;
};

// Read original triangle instances from the retained registration target.
// Output uses the same +Y-up metric federation placement as the viewport.
[[nodiscard]] IfcSurveySurface ExtractIfcSurveySurface(const geometry::ifc::IfcFederationSource& source,
    const SurveyRegistration& registration, std::string_view sourceKey, std::stop_token stop = {});

} // namespace container::util

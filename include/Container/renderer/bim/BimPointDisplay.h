#pragma once

#include <cstdint>

namespace container::renderer {

inline constexpr char kSurveyDeviationPointSourceId[] = "survey:deviation-points";
inline constexpr char kSurveyCoverageProbeSourceId[] = "survey:coverage-probes";

// Match the object flag and wireframe color selector in wireframe_debug.slang.
inline constexpr uint32_t kBimObjectFlagPointVertexColor = 1u << 6;
inline constexpr uint32_t kWireframeAuthoredPointColor = 2u;

} // namespace container::renderer

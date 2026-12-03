#pragma once

#include "Container/robotics/BimSceneSource.h"

#include <glm/mat4x4.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace container::robotics {

inline constexpr std::string_view kBimMovingGeometrySchema = "container.bim-moving-geometry";
inline constexpr std::string_view kBimMovingGeometryTransformConvention = "worldFromAuthoredWorld-column-major";
inline constexpr size_t kBimMovingGeometryMaxOccurrences = 8;

struct BimMovingGeometryReplay {
  std::string sourceNamespace;
  BimSceneSource sceneSource;
  // Canonical IFC door IDs in recording order.
  std::vector<std::string> entityIds;
  // Dense by committed simulation tick, then occurrence. Deltas transform
  // authored REP-103 world metres to the corresponding committed world pose.
  std::vector<std::vector<glm::dmat4>> tickDeltas;
};

} // namespace container::robotics

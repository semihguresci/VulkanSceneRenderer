#pragma once

#include "Container/robotics/BimCollisionGeometry.h"
#include "Container/robotics/CameraLayout.h"
#include "Container/robotics/DifferentialDrive.h"

#include <optional>
#include <string_view>
#include <vector>

namespace container::robotics {

struct BimInspectionTargetGeometry {
  std::optional<glm::dvec3> lookAt;
  std::vector<CameraLayoutSurfaceSample> samples;
};

// Resolve a canonical robotics entity ID using the exact metric optical mesh.
// An unsupported or unmeasurable target returns no look-at point or samples.
[[nodiscard]] BimInspectionTargetGeometry inspectBimTargetGeometry(
    const CookedBimCollision& optical, std::string_view entityId);

// A horizontal pinhole camera at the specified height above committed feet,
// facing the robot's REP-103 forward axis. The result carries the authored
// intrinsics and the resolved camera axes and mount.
[[nodiscard]] CameraPlacementCandidate makeBimInspectionCamera(
    const DrivePose& pose, double cameraHeightMeters, const SensorCameraSettings& settings);

} // namespace container::robotics

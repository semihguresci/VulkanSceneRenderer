#include "Container/robotics/BimInspectionVision.h"

#include <glm/common.hpp>

#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace container::robotics {

BimInspectionTargetGeometry inspectBimTargetGeometry(const CookedBimCollision& optical, std::string_view entityId) {
  if (entityId.empty()) return {};

  std::vector<std::array<glm::dvec3, 3>> triangles;
  glm::dvec3 minimum(std::numeric_limits<double>::infinity());
  glm::dvec3 maximum(-std::numeric_limits<double>::infinity());
  for (const auto& collider : optical.colliders) {
    if (collider.entityId != entityId || !collider.mesh) continue;
    const auto& mesh = *collider.mesh;
    if (mesh.indices.size() % 3 != 0 ||
        mesh.indices.size() / 3 > kCameraPlacementMaxTargetTriangles - triangles.size()) return {};
    for (size_t index = 0; index < mesh.indices.size(); index += 3) {
      std::array<glm::dvec3, 3> triangle;
      for (size_t corner = 0; corner < 3; ++corner) {
        const auto vertex = mesh.indices[index + corner];
        if (vertex >= mesh.vertices.size()) return {};
        auto& world = triangle[corner];
        world = collider.originMeters + glm::dvec3(mesh.vertices[vertex]);
        minimum = glm::min(minimum, world);
        maximum = glm::max(maximum, world);
      }
      triangles.push_back(triangle);
    }
  }
  auto samples = sampleCameraLayoutSurface(triangles);
  if (samples.empty()) return {};
  const glm::dvec3 lookAt(std::midpoint(minimum.x, maximum.x), std::midpoint(minimum.y, maximum.y),
                         std::midpoint(minimum.z, maximum.z));
  return {lookAt, std::move(samples)};
}

CameraPlacementCandidate makeBimInspectionCamera(
    const DrivePose& pose, double cameraHeightMeters, const SensorCameraSettings& settings) {
  if (!std::isfinite(cameraHeightMeters) || cameraHeightMeters <= 0.0 || !std::isfinite(pose.yaw))
    throw std::invalid_argument("Inspection camera requires a finite heading and positive mount height");
  CameraPlacementCandidate result{.name = "Inspection camera", .settings = settings};
  result.settings.baseFromCamera = SensorCameraSettings{}.baseFromCamera;
  result.settings.baseFromCamera.position.z = cameraHeightMeters;
  const SensorCameraPose worldFromBase{pose.position, glm::angleAxis(pose.yaw, glm::dvec3(0, 0, 1))};
  const SensorSchedule singleFrame(1, 1'000);
  result.frame = makeSensorCameraFrame(result.settings, singleFrame, 0, worldFromBase);
  return result;
}

} // namespace container::robotics

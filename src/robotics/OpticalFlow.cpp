#include "Container/robotics/OpticalFlow.h"

#include "Container/robotics/SensorCamera.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace container::robotics {
namespace {

using InstanceTransforms = std::unordered_map<uint32_t, glm::dmat4>;

bool validDepth(double depth, const SensorCameraSettings& camera) {
  return std::isfinite(depth) && depth >= camera.nearMeters && depth <= camera.farMeters;
}

double depthTolerance(double depthMeters) {
  return std::max(0.0001, depthMeters * 0.00002);
}

InstanceTransforms checkedPoses(std::span<const OpticalFlowRigidPose> poses) {
  InstanceTransforms result;
  result.reserve(poses.size());
  for (const auto& pose : poses) {
    if (pose.instanceId == 0 || !result.emplace(pose.instanceId, pose.worldFromAuthoredWorld).second)
      throw std::invalid_argument("Optical flow requires unique nonzero moving instance IDs");
    validateSensorCameraFrame({.worldFromCamera = pose.worldFromAuthoredWorld});
  }
  return result;
}

InstanceTransforms movedCameraTransforms(const glm::dmat4& worldFromSourceCamera,
                                         const glm::dmat4& destinationCameraFromWorld,
                                         const InstanceTransforms& sourcePoses,
                                         const InstanceTransforms& destinationPoses) {
  InstanceTransforms result;
  result.reserve(sourcePoses.size());
  for (const auto& [id, worldFromAuthored] : sourcePoses) {
    const auto atDestination = destinationPoses.find(id);
    if (atDestination == destinationPoses.end())
      throw std::invalid_argument("Optical flow requires matching moving instance IDs across both observations");
    result.emplace(id, destinationCameraFromWorld * atDestination->second *
                       glm::inverse(worldFromAuthored) * worldFromSourceCamera);
  }
  return result;
}

struct PixelAxis {
  uint32_t first, second;
  double fraction;
};

PixelAxis targetFootprint(double edgeCoordinate, uint32_t extent) {
  const double centreCoordinate = std::clamp(edgeCoordinate - 0.5, 0.0, double(extent - 1));
  const auto first = static_cast<uint32_t>(centreCoordinate);
  const double fraction = centreCoordinate - first;
  return {first, first + uint32_t(fraction > 0.0), fraction};
}

double destinationDepthAt(const SensorCameraSettings& camera, std::span<const OpticalFlowSurfacePixel> image,
                          glm::dvec2 projected, const OpticalFlowSurfacePixel& nearest) {
  const auto x = targetFootprint(projected.x, camera.width);
  const auto y = targetFootprint(projected.y, camera.height);
  if (nearest.instanceId == 0 || (x.fraction == 0.0 && y.fraction == 0.0))
    return nearest.axialDepthMeters;

  const auto pixel = [&](uint32_t column, uint32_t row) -> const OpticalFlowSurfacePixel& {
    return image[size_t(row) * camera.width + column];
  };
  const std::array taps{pixel(x.first, y.first), pixel(x.second, y.first),
                        pixel(x.first, y.second), pixel(x.second, y.second)};
  std::array<double, 4> inverseDepths{};
  double shallowest = nearest.axialDepthMeters;
  double deepest = shallowest;
  for (size_t i = 0; i < taps.size(); ++i) {
    const auto& tap = taps[i];
    if (tap.instanceId != nearest.instanceId || !validDepth(tap.axialDepthMeters, camera))
      return nearest.axialDepthMeters;
    shallowest = std::min(shallowest, double(tap.axialDepthMeters));
    deepest = std::max(deepest, double(tap.axialDepthMeters));
    inverseDepths[i] = 1.0 / tap.axialDepthMeters;
  }

  // Inverse depth is affine across a projected plane. A same-ID occurrence
  // can still occlude itself. Reject interpolation across a large depth step
  // or a non-planar 2x2 footprint; the nearest observed ray remains evidence.
  constexpr double maxRelativeDepthStep = 0.05;
  const auto [topLeft, topRight, bottomLeft, bottomRight] = inverseDepths;
  const double inverseTolerance = depthTolerance(shallowest) / (shallowest * shallowest);
  if (deepest - shallowest > maxRelativeDepthStep * shallowest ||
      std::abs(topLeft + bottomRight - topRight - bottomLeft) > inverseTolerance)
    return nearest.axialDepthMeters;
  return 1.0 / std::lerp(std::lerp(topLeft, topRight, x.fraction),
                         std::lerp(bottomLeft, bottomRight, x.fraction), y.fraction);
}

float pixelDisplacement(double value) {
  // Pinhole roundoff on identical views should serialize as a valid zero.
  return std::abs(value) < 1e-10 ? 0.0f : static_cast<float>(value);
}

OpticalFlowPlane computePlane(const SensorCameraSettings& camera, const OpticalFlowFrameView& source,
                              const OpticalFlowFrameView& destination, const InstanceTransforms& sourcePoses,
                              const InstanceTransforms& destinationPoses) {
  using enum OpticalFlowStatus;
  const auto destinationCameraFromWorld = glm::inverse(destination.frame.worldFromCamera);
  const auto staticTransform = destinationCameraFromWorld * source.frame.worldFromCamera;
  const auto movingTransforms = movedCameraTransforms(source.frame.worldFromCamera, destinationCameraFromWorld,
                                                     sourcePoses, destinationPoses);
  constexpr float invalidFlow = std::numeric_limits<float>::quiet_NaN();
  const size_t count = source.surfaces.size();
  OpticalFlowPlane result{std::vector<float>(count, invalidFlow), std::vector<float>(count, invalidFlow),
                          std::vector<uint32_t>(count, uint32_t(InvalidSourceDepth))};
  for (uint32_t row = 0; row < camera.height; ++row) {
    const double v = double(row) + 0.5;
    const double rayY = (camera.cy - v) / camera.fy;
    for (uint32_t column = 0; column < camera.width; ++column) {
      const size_t index = size_t(row) * camera.width + column;
      const auto& surface = source.surfaces[index];
      const double depth = surface.axialDepthMeters;
      auto& status = result.status[index];
      if (surface.instanceId == 0 && depth == 0.0) {
        status = uint32_t(Background);
        continue;
      }
      if (!validDepth(depth, camera)) continue;
      if (surface.instanceId == 0) {
        status = uint32_t(Unresolved);
        continue;
      }

      const double u = double(column) + 0.5;
      const auto moved = movingTransforms.find(surface.instanceId);
      const auto& transform = moved == movingTransforms.end() ? staticTransform : moved->second;
      const glm::dvec4 transformed = transform * glm::dvec4((u - camera.cx) / camera.fx * depth,
                                                          rayY * depth, -depth, 1.0);
      const double destinationDepth = -transformed.z;
      if (!validDepth(destinationDepth, camera)) {
        status = uint32_t(OutOfView);
        continue;
      }
      const glm::dvec2 projected(camera.cx + camera.fx * (transformed.x / destinationDepth),
                                camera.cy - camera.fy * (transformed.y / destinationDepth));
      if (!std::isfinite(projected.x) || !std::isfinite(projected.y) ||
          projected.x < 0.0 || projected.x >= double(camera.width) ||
          projected.y < 0.0 || projected.y >= double(camera.height)) {
        status = uint32_t(OutOfView);
        continue;
      }

      // Edge coordinates: floor selects the nearest centre, breaking ties
      // toward increasing coordinates.
      const size_t destinationIndex = size_t(projected.y) * camera.width + size_t(projected.x);
      const auto& nearest = destination.surfaces[destinationIndex];
      if (!validDepth(nearest.axialDepthMeters, camera)) {
        status = uint32_t(MissingDestinationDepth);
        continue;
      }
      const double observed = destinationDepthAt(camera, destination.surfaces, projected, nearest);
      const double tolerance = depthTolerance(destinationDepth);
      if (observed + tolerance < destinationDepth) {
        status = uint32_t(Occluded);
      } else if (observed - tolerance > destinationDepth || nearest.instanceId != surface.instanceId) {
        status = uint32_t(Unresolved);
      } else {
        status = uint32_t(Valid);
        result.uPixels[index] = pixelDisplacement(projected.x - u);
        result.vPixels[index] = pixelDisplacement(projected.y - v);
      }
    }
  }
  return result;
}

} // namespace

OpticalFlow computeOpticalFlow(const SensorCameraSettings& settings, const OpticalFlowFrameView& from,
                               const OpticalFlowFrameView& to) {
  validateSensorCameraSettings(settings);
  if (const auto& lens = settings.distortion;
      lens && (lens->k1 != 0.0 || lens->k2 != 0.0 || lens->k3 != 0.0 || lens->p1 != 0.0 || lens->p2 != 0.0))
    throw std::invalid_argument("Optical flow requires an undistorted pinhole camera");
  validateSensorCameraFrame(from.frame);
  validateSensorCameraFrame(to.frame);
  if (to.frame.sampleIndex <= from.frame.sampleIndex || to.frame.tick <= from.frame.tick ||
      to.frame.seconds <= from.frame.seconds)
    throw std::invalid_argument("Optical flow requires strictly increasing sample index, tick and time");

  const size_t count = size_t(settings.width) * settings.height;
  if (from.surfaces.size() != count || to.surfaces.size() != count)
    throw std::invalid_argument("Optical flow depth grid size does not match the calibrated image dimensions");
  const auto fromPoses = checkedPoses(from.moving);
  const auto toPoses = checkedPoses(to.moving);
  if (fromPoses.size() != toPoses.size())
    throw std::invalid_argument("Optical flow requires matching moving instance IDs across both observations");

  return {computePlane(settings, from, to, fromPoses, toPoses),
          computePlane(settings, to, from, toPoses, fromPoses)};
}

} // namespace container::robotics

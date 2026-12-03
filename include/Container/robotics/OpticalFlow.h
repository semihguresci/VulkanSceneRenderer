#pragma once

#include <glm/mat4x4.hpp>

#include <cstdint>
#include <span>
#include <vector>

namespace container::robotics {

struct SensorCameraFrame;
struct SensorCameraSettings;

struct OpticalFlowSurfacePixel {
  float axialDepthMeters{};
  uint32_t instanceId{};
};

struct OpticalFlowRigidPose {
  uint32_t instanceId{};
  glm::dmat4 worldFromAuthoredWorld{1.0};
};

struct OpticalFlowFrameView {
  const SensorCameraFrame& frame;
  std::span<const OpticalFlowSurfacePixel> surfaces;
  // Both observations must provide exactly the same unique moving instance IDs.
  // Any identified surface outside this list has a static world pose.
  std::span<const OpticalFlowRigidPose> moving;
};

enum class OpticalFlowStatus : uint32_t {
  Valid = 0,
  Background = 1,
  OutOfView = 2,
  Occluded = 3,
  MissingDestinationDepth = 4,
  Unresolved = 5,
  InvalidSourceDepth = 6,
};

struct OpticalFlowPlane {
  // Destination minus source in pixels, with +U right and +V down.
  // Both components are NaN for any status other than Valid.
  std::vector<float> uPixels, vPixels;
  std::vector<uint32_t> status;
};

struct OpticalFlow {
  OpticalFlowPlane forward, backward;
};

// Each output plane is aligned with its source observation. The input depths are
// unjittered, undistorted axial metres. Pixel (x,y) has centre (x+0.5,y+0.5).
// Sample index, tick and seconds must increase from the first view to the second.
// Neither the displacement nor the visibility test assumes consecutive ticks.
[[nodiscard]] OpticalFlow computeOpticalFlow(const SensorCameraSettings& settings,
                                             const OpticalFlowFrameView& from,
                                             const OpticalFlowFrameView& to);

} // namespace container::robotics

#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include <glm/mat4x4.hpp>

namespace container::robotics {
struct SensorCameraSettings;
}

namespace container::renderer {

struct BopGeometryModel;

struct BopSilhouette {
  // Packed row-major centre crop. Pixel i is bit i % 8 in byte i / 8.
  std::vector<uint8_t> inFrameMask;
  uint32_t allPixels{};
  // Bounds of the full silhouette in coordinates relative to the centre crop.
  // BOP reports max-minus-min extents and [-1,-1,-1,-1] for no projection.
  std::array<int32_t, 4> bbox{-1, -1, -1, -1};
};

// Evaluate one model in isolation on a 3x calibrated raster and retain its
// centre crop along with the full pixel count, including image truncation.
// cameraFromModel maps metric model axes to +X right, +Y up, -Z forward.
[[nodiscard]] BopSilhouette rasterizeBopSilhouette(
    const BopGeometryModel& model, const robotics::SensorCameraSettings& settings,
    const glm::dmat4& cameraFromModel);

} // namespace container::renderer

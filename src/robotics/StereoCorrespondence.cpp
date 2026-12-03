#include "Container/robotics/StereoCorrespondence.h"

#include "Container/robotics/SensorCamera.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::robotics {
namespace {

bool distorted(const SensorCameraSettings& settings) {
  if (!settings.distortion) return false;
  const auto& d = *settings.distortion;
  return d.k1 != 0 || d.k2 != 0 || d.k3 != 0 || d.p1 != 0 || d.p2 != 0;
}

bool validDepth(float depth, const SensorCameraSettings& settings) {
  return std::isfinite(depth) && depth >= settings.nearMeters && depth <= settings.farMeters;
}

double targetDepthAt(std::span<const StereoSurfacePixel> targetRow, double x, size_t nearest,
                     const SensorCameraSettings& settings) {
  const double nearestDepth = targetRow[nearest].axialDepthMeters;
  const double sampleX = x - 0.5;
  const auto firstCenter = std::floor(sampleX);
  const double weight = sampleX - firstCenter;
  if (weight == 0 || firstCenter < 0 || firstCenter + 1 >= static_cast<double>(targetRow.size()))
    return nearestDepth;

  const auto first = static_cast<size_t>(firstCenter);
  const auto& a = targetRow[first];
  const auto& b = targetRow[first + 1];
  // Reciprocal axial depth is affine across a projected plane. Use it only
  // between adjacent samples with shared identity and a bounded depth step.
  // Even the same object can occlude itself at a depth discontinuity.
  constexpr double neighborRelativeDepthLimit = .05;
  if (a.objectId == 0 || a.objectId != b.objectId || !validDepth(a.axialDepthMeters, settings) ||
      !validDepth(b.axialDepthMeters, settings) ||
      std::abs(double(a.axialDepthMeters) - b.axialDepthMeters) >
          neighborRelativeDepthLimit * std::min(a.axialDepthMeters, b.axialDepthMeters))
    return nearestDepth;
  return 1.0 / std::lerp(1.0 / a.axialDepthMeters, 1.0 / b.axialDepthMeters, weight);
}

StereoDisparityPlane computePlane(const SensorCameraSettings& settings, double principalOffset,
                                  double signedFocalBaseline, std::span<const StereoSurfacePixel> source,
                                  std::span<const StereoSurfacePixel> target) {
  using enum StereoMatchStatus;
  StereoDisparityPlane result{
      std::vector<float>(source.size(), std::numeric_limits<float>::quiet_NaN()),
      std::vector<uint32_t>(source.size(), uint32_t(InvalidSourceDepth))};
  for (uint32_t row = 0; row < settings.height; ++row) {
    const size_t rowOffset = size_t(row) * settings.width;
    const auto targetRow = target.subspan(rowOffset, settings.width);
    for (uint32_t column = 0; column < settings.width; ++column) {
      const size_t pixel = rowOffset + column;
      const auto& surface = source[pixel];
      if (!validDepth(surface.axialDepthMeters, settings)) continue;

      const double z = surface.axialDepthMeters;
      const double disparity = signedFocalBaseline / z + principalOffset;
      const double targetX = double(column) + 0.5 - disparity;
      if (targetX < 0 || targetX >= settings.width || !std::isfinite(targetX)) {
        result.status[pixel] = uint32_t(OutOfImage);
        continue;
      }

      // Edge coordinates: floor selects the nearest center, with ties
      // toward increasing pixel coordinates.
      const auto nearest = static_cast<size_t>(targetX);
      const auto& opposing = targetRow[nearest];
      if (!validDepth(opposing.axialDepthMeters, settings)) {
        result.status[pixel] = uint32_t(InvalidTargetDepth);
        continue;
      }

      const double targetDepth = targetDepthAt(targetRow, targetX, nearest, settings);
      const double tolerance = std::max(0.0001, z * 0.00002);
      if (targetDepth + tolerance < z) {
        result.status[pixel] = uint32_t(Occluded);
      } else if (targetDepth - tolerance > z ||
                 (surface.objectId != 0 && opposing.objectId != 0 && surface.objectId != opposing.objectId)) {
        result.status[pixel] = uint32_t(Unresolved);
      } else {
        result.status[pixel] = uint32_t(Valid);
        result.disparityPixels[pixel] = static_cast<float>(disparity);
      }
    }
  }
  return result;
}

} // namespace

StereoCorrespondence computeStereoCorrespondence(
    const SensorCameraSettings& left, const SensorCameraSettings& right, double baselineMeters,
    std::span<const StereoSurfacePixel> leftSurface, std::span<const StereoSurfacePixel> rightSurface) {
  validateSensorCameraSettings(left);
  validateSensorCameraSettings(right);
  if (left.width != right.width || left.height != right.height || left.fx != right.fx || left.fy != right.fy ||
      left.cy != right.cy || left.nearMeters != right.nearMeters || left.farMeters != right.farMeters ||
      distorted(left) || distorted(right))
    throw std::invalid_argument("Stereo correspondence requires matching rectified pinhole intrinsics and clipping planes");
  const double focalBaseline = left.fx * baselineMeters;
  if (!(baselineMeters > 0) || !std::isfinite(focalBaseline))
    throw std::invalid_argument("Stereo correspondence requires a positive finite baseline in metres");
  const auto pixels = size_t(left.width) * left.height;
  if (leftSurface.size() != pixels || rightSurface.size() != pixels)
    throw std::invalid_argument("Stereo depth grid size does not match the calibrated image dimensions");

  const double principalOffset = left.cx - right.cx;
  return {computePlane(left, principalOffset, focalBaseline, leftSurface, rightSurface),
          computePlane(right, -principalOffset, -focalBaseline, rightSurface, leftSurface)};
}

} // namespace container::robotics

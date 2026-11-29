#pragma once

#include "Container/renderer/bim/MeasurementRegionSelection.h"

#include <array>
#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace container::renderer {

struct MeasurementRegionClipFrame {
  glm::dvec3 center{};
  glm::dmat3 axes{1.0};
  glm::dvec3 halfExtents{};
  glm::dvec3 boundaryTolerance{};

  [[nodiscard]] glm::dvec3 toLocal(glm::dvec3 world) const;
  [[nodiscard]] glm::dvec3 toWorld(glm::dvec3 local) const;
  [[nodiscard]] glm::dvec3 snapLocalToBoundary(glm::dvec3 local) const;
};

// Uses the same Rz * Ry * Rx orientation as box selection. Each local axis
// snaps points within 64 double epsilons of its half-extent to the nominal
// boundary. All frame dimensions and tolerances are in renderer world units.
[[nodiscard]] std::optional<MeasurementRegionClipFrame> MakeMeasurementRegionClipFrame(
    const MeasurementRegionBox &box);

struct MeasurementRegionSurfaceClip {
  double area{};
  size_t clippedFaceCount{};
  size_t invalidFaceCount{};
  bool previewTruncated{};
  std::vector<std::array<glm::dvec3, 3>> previewTriangles;
};

// Computes area in squared renderer units, summing the positive-area clipped
// parts of the source triangles. Coincident source faces count independently.
// Boundary-only lines and points have zero area. No synthetic box caps are
// included. A preview cap limits only the returned world-space triangles.
[[nodiscard]] MeasurementRegionSurfaceClip ClipMeasurementRegionSurface(
    std::span<const std::array<glm::dvec3, 3>> worldTriangles,
    const MeasurementRegionClipFrame &frame, size_t previewLimit = 8192);

}  // namespace container::renderer

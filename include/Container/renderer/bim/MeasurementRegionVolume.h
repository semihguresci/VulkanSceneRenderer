#pragma once

#include "Container/renderer/bim/MeasurementSolidVolume.h"

namespace container::renderer {

struct MeasurementRegionBox;

enum class MeasurementRegionVolumeStatus { Clipped, Empty, InvalidSource, BooleanFailed };

struct MeasurementRegionVolumeEntry {
  uint32_t seedFace{};
  std::optional<double> materialVolumeWorld;
  size_t cavityCount{};
  MeasurementSolidVolumeStatus sourceStatus{MeasurementSolidVolumeStatus::Valid};
  MeasurementRegionVolumeStatus status{MeasurementRegionVolumeStatus::InvalidSource};
};

struct MeasurementRegionVolumeReport {
  bool validRegion{};
  std::vector<MeasurementRegionVolumeEntry> entries;
  std::vector<std::array<glm::dvec3, 2>> offendingEdges;
  size_t matchedSeams{};
  glm::dvec3 boundaryTolerance{};
  // Includes the Boolean boundary on the region planes. This geometry should
  // not contribute to a quantity measuring only the original source surface.
  std::vector<std::array<glm::dvec3, 3>> clippedBoundaryTriangles;
  bool previewTruncated{};
};

[[nodiscard]] std::string_view MeasurementRegionVolumeStatusText(MeasurementRegionVolumeStatus);

// Evaluate one source occurrence. No union is taken across its material rows
// or across separate calls. Empty intersections report zero cubic world units.
[[nodiscard]] MeasurementRegionVolumeReport MeasureRegionMaterialVolume(
    const MeasurementValidatedSolidSelection &selection, const MeasurementRegionBox &box,
    size_t previewLimit = 8192u);

} // namespace container::renderer

#pragma once

#include "Container/renderer/bim/MeasurementSolidIntersection.h"

#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace container::renderer {

class MeasurementSurfaceTopology;

enum class MeasurementSolidVolumeStatus {
  Valid,
  UnavailableFace,
  Open,
  NonManifold,
  NonOrientable,
  Degenerate,
  SelfIntersection,
  ShellContact,
  IndeterminateContainment,
};

struct MeasurementSolidVolumeEntry {
  uint32_t seedFace{};
  std::optional<double> materialVolumeWorld;
  size_t cavityCount{};
  MeasurementSolidVolumeStatus status{MeasurementSolidVolumeStatus::Valid};
};

struct MeasurementSolidVolumeReport {
  // One row for each material solid or invalid component. Cavity shells
  // contribute to the enclosing solid's cavity count and subtracted volume.
  std::vector<MeasurementSolidVolumeEntry> entries;
  std::vector<std::array<glm::dvec3, 2>> offendingEdges;
  // Exact opposing boundary pairs restored for this volume calculation.
  size_t matchedSeams{};
};

struct MeasurementValidatedMaterialSolid {
  uint32_t seedFace{};
  std::vector<MeasurementSolidTriangle> exterior;
  // Each cavity is stored with outward winding about its own enclosed void.
  std::vector<std::vector<MeasurementSolidTriangle>> cavities;
};

struct MeasurementValidatedSolidSelection {
  MeasurementSolidVolumeReport report;
  std::vector<MeasurementValidatedMaterialSolid> solids;
};

[[nodiscard]] std::string_view MeasurementSolidVolumeStatusText(
    MeasurementSolidVolumeStatus status);

// Resolve volume in cubic renderer units for a single source occurrence.
// Orientable face winding is normalized consistently and mirrored shells
// are accepted. Closed, disjoint shells nested within this occurrence use
// even-odd parity. Shell contact invalidates ambiguous containment.
[[nodiscard]] MeasurementSolidVolumeReport MeasureSelectedSolidVolume(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds);

// Retain only the validated material boundary meshes for downstream CSG.
[[nodiscard]] MeasurementValidatedSolidSelection ValidateSelectedSolidVolume(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds);

} // namespace container::renderer

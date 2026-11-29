#pragma once

#include "Container/renderer/bim/MeasurementSolidVolume.h"

#include <glm/vec3.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace container::renderer {

enum class MeasurementThicknessStatus {
  Valid,
  InvalidEntry,
  EntryOnEdge,
  InvalidDirection,
  Grazing,
  PointsOutOfMaterial,
  InvalidSolid,
  MissingExit,
  AmbiguousExit,
};

struct MeasurementThicknessEndpoint {
  uint32_t face{std::numeric_limits<uint32_t>::max()};
  glm::dvec3 barycentric{0.0}; // Original source triangle order.
  glm::dvec3 worldPosition{0.0};
};

struct ViewportMeasurementThickness {
  MeasurementThicknessStatus status{MeasurementThicknessStatus::InvalidEntry};
  std::optional<MeasurementSolidVolumeStatus> solidStatus;
  MeasurementThicknessEndpoint entry;
  MeasurementThicknessEndpoint exit;
  glm::dvec3 direction{0.0}; // Unit world vector from entry through material.
  double distance{};          // Renderer units, before physical calibration.

  [[nodiscard]] bool valid() const { return status == MeasurementThicknessStatus::Valid; }
};

[[nodiscard]] std::string_view MeasurementThicknessStatusText(MeasurementThicknessStatus status);

// Use the complete source faces of only the picked occurrence so that nested
// voids remain visible to the solid validator. Trace only the one material
// solid whose exterior or cavity owns the picked face. A null direction uses
// the normalized inward geometric normal from the validated solid winding.
[[nodiscard]] ViewportMeasurementThickness MeasureViewportThickness(
    const MeasurementSurfaceTopology &topology, std::span<const uint32_t> faceIds,
    uint32_t entryFace, glm::dvec3 entryBarycentric,
    std::optional<glm::dvec3> worldDirection = std::nullopt);

// The validation and topology must describe the same occurrence and placement.
// A renderer can validate once and reuse the result for successive probes.
[[nodiscard]] ViewportMeasurementThickness MeasureViewportThickness(
    const MeasurementSurfaceTopology &topology, const MeasurementValidatedSolidSelection &validated,
    uint32_t entryFace, glm::dvec3 entryBarycentric,
    std::optional<glm::dvec3> worldDirection = std::nullopt);

} // namespace container::renderer

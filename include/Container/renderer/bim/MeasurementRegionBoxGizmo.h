#pragma once

#include "Container/renderer/bim/MeasurementRegionSelection.h"

namespace container::renderer {

struct MeasurementRegionBoxGizmo {
  glm::dmat3 axes{1.0};
  // Negative and positive face, in pairs for local X, Y, and Z.
  std::array<glm::dvec3, 6> faceCenters{};
  // Offset from the center to the rotation marker for each local axis.
  std::array<glm::dvec3, 3> rotationRadials{};
};

[[nodiscard]] std::optional<MeasurementRegionBoxGizmo>
BuildMeasurementRegionBoxGizmo(const MeasurementRegionBox& box);

struct MeasurementRegionBoxDrag {
  enum class Handle { Center, Face, Rotation };
  MeasurementRegionBox initial;
  glm::dmat3 axes{1.0};
  glm::dmat4 inverseViewProjection{1.0};
  glm::dvec2 framebufferExtent{0.0};
  glm::dvec2 origin{0.0};
  glm::dvec2 pointerGain{0.0};
  double depth{};
  double sign{1.0};
  uint32_t axis{};
  Handle handle{Handle::Center};
};

[[nodiscard]] std::optional<MeasurementRegionBoxDrag> BeginMeasurementRegionBoxDrag(
    const MeasurementRegionBox& box, const glm::dmat4& viewProjection,
    glm::dvec2 framebufferExtent, glm::dvec2 pointer, double radiusPixels);

[[nodiscard]] std::optional<MeasurementRegionBox> UpdateMeasurementRegionBoxDrag(
    const MeasurementRegionBoxDrag& drag, glm::dvec2 pointer);

} // namespace container::renderer

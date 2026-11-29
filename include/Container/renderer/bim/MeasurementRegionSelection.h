#pragma once

#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementSurfaceSelection.h"

#include <glm/mat3x3.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace container::renderer {

enum class MeasurementRegionMode { Click, Rectangle, Lasso, Box };
enum class MeasurementRegionTarget { Faces, Occurrences };
enum class MeasurementRegionVisibility { Visible, Through };
enum class MeasurementRegionBoxRule { Intersects, Contained };

struct MeasurementRegionBox {
  glm::dvec3 center{0.0};
  glm::dvec3 rotationDegrees{0.0};
  glm::dvec3 dimensions{1.0};
};

struct MeasurementRegionFace {
  MeasurementSurfaceSelection::Occurrence occurrence;
  uint32_t id{};
  std::array<glm::dvec3, 3> worldPositions{};
  MeasurementTriangleCullMode cullMode{MeasurementTriangleCullMode::None};
  bool selectable{true};
  bool displayed{true};
};

// Each occurrence's source face IDs are sorted and unique.
using MeasurementRegionHits =
    std::map<MeasurementSurfaceSelection::Occurrence, std::vector<uint32_t>>;

// The closed polygon uses upper-left framebuffer coordinates and even-odd fill.
// Keep planes retain the nonnegative world half-space; excluded box planes
// remove their shared volume. Visible uses culled geometric depth at pixel
// centers, with displayed nonselectable faces contributing as occluders.
[[nodiscard]] MeasurementRegionHits SelectMeasurementScreenRegion(
    std::span<const MeasurementRegionFace> faces, std::span<const glm::dvec2> polygon,
    const glm::dmat4 &viewProjection, glm::ivec2 framebufferExtent,
    MeasurementRegionTarget target, MeasurementRegionVisibility visibility,
    std::span<const glm::dvec4> keepPlanes = {},
    std::span<const glm::dvec4> excludedBoxPlanes = {});

// Box tests are inclusive. Full containment of an occurrence requires every
// supplied authored face of that occurrence to be inside the box.
[[nodiscard]] MeasurementRegionHits SelectMeasurementBox(
    std::span<const MeasurementRegionFace> faces, const MeasurementRegionBox &box,
    MeasurementRegionTarget target, MeasurementRegionBoxRule rule);

// World axes of the oriented box. Euler angles are applied as Rz * Ry * Rx.
[[nodiscard]] std::optional<glm::dmat3> MeasurementRegionBoxAxes(const MeasurementRegionBox &box);

} // namespace container::renderer

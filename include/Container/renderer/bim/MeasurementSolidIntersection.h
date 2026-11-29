#pragma once

#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace container::renderer {

struct MeasurementSolidTriangle {
  std::array<glm::dvec3, 3> points{};
  std::array<size_t, 3> vertexIds{};
  size_t shell{};
  // Occurrence-local authored triangle ID, unchanged by orientation repair.
  uint32_t sourceFace{std::numeric_limits<uint32_t>::max()};
};

struct MeasurementSolidContact {
  size_t first{};
  size_t second{};
};

// The input triangles are finite and nondegenerate. A same-shell pair may
// meet along its common canonical source vertex or edge after seam repair.
[[nodiscard]] std::optional<MeasurementSolidContact> FindMeasurementSolidContact(
    std::span<const MeasurementSolidTriangle> triangles);

// Every surface contact between distinct shells is ambiguous. The result
// indexes the first and second input spans respectively.
[[nodiscard]] std::optional<MeasurementSolidContact> FindMeasurementSolidContact(
    std::span<const MeasurementSolidTriangle> first,
    std::span<const MeasurementSolidTriangle> second);

// Call only with an oriented, validated closed shell. Either global winding
// direction works. A boundary point or unresolved winding returns nullopt.
[[nodiscard]] std::optional<bool> IsPointInsideMeasurementShell(
    glm::dvec3 point, std::span<const MeasurementSolidTriangle> orientedShell);

}  // namespace container::renderer

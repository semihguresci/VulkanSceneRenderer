#pragma once

#include <glm/vec3.hpp>

#include <array>
#include <cstddef>
#include <limits>
#include <span>
#include <vector>

namespace container::renderer {

enum class MeasurementAreaPlane { AsDrawn, XY, XZ, YZ };

enum class PlanarAreaError {
  None,
  InsufficientPoints,
  NonFinitePoint,
  DegenerateLoop,
  OffPlane,
  SelfIntersection,
  IntersectingLoops,
  HoleOutside,
  NestedHoles,
  TriangulationFailed,
};

struct PlanarAreaResult {
  PlanarAreaError error{PlanarAreaError::None};
  size_t offendingLoop{std::numeric_limits<size_t>::max()};
  size_t offendingVertex{std::numeric_limits<size_t>::max()};
  double area{};
  double perimeter{};
  double coplanarityTolerance{};
  double closureTolerance{};
  std::vector<double> loopLengths;
  std::vector<std::vector<glm::dvec3>> planarLoops;
  std::vector<std::array<glm::dvec3, 3>> fillTriangles;
};

// Outer loop first, then nonoverlapping holes. Loops close implicitly and may
// repeat the first point at the end within the closure tolerance. Explicit
// projections pass through the first outer point. Results use renderer units.
[[nodiscard]] PlanarAreaResult CalculateMeasurementPlanarArea(
    std::span<const std::span<const glm::dvec3>> loops,
    MeasurementAreaPlane plane = MeasurementAreaPlane::AsDrawn);

} // namespace container::renderer

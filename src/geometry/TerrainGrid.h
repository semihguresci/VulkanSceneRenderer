#pragma once

#include "Container/geometry/TerrainSurface.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

#include <glm/matrix.hpp>

namespace container::geometry::detail {

inline constexpr double kGridEpsilon = 32.0 * std::numeric_limits<double>::epsilon();

[[nodiscard]] inline bool finite(glm::dvec2 value) {
  return std::isfinite(value.x) && std::isfinite(value.y);
}

struct Grid {
  const TerrainGridView& view;
  glm::dvec2 offset;
  glm::dmat2 projectedFromPixel;
  glm::dmat2 pixelFromProjected;

  explicit Grid(const TerrainGridView& source, glm::dvec2 origin = glm::dvec2(0.0))
      : view(source),
        offset(source.pixelCenterTransform[0] - origin.x, source.pixelCenterTransform[3] - origin.y),
        projectedFromPixel(
            glm::dvec2(source.pixelCenterTransform[1], source.pixelCenterTransform[4]),
            glm::dvec2(source.pixelCenterTransform[2], source.pixelCenterTransform[5])) {
    if (view.width == 0 || view.height == 0 ||
        view.width > kMaxTerrainGridSamples / view.height) {
      throw std::invalid_argument("Terrain grid dimensions exceed the supported sample window.");
    }
    const auto samples = static_cast<size_t>(view.width) * view.height;
    if (view.elevations.size() != samples || (!view.valid.empty() && view.valid.size() != samples)) {
      throw std::invalid_argument("Terrain grid samples and validity mask must match the window dimensions.");
    }
    const auto column = projectedFromPixel[0];
    const auto row = projectedFromPixel[1];
    if (!finite(offset) || !finite(column) || !finite(row)) {
      throw std::invalid_argument("Terrain pixel geotransform must be finite.");
    }
    const auto scale = (std::max)({std::abs(column.x), std::abs(column.y),
                                  std::abs(row.x), std::abs(row.y)});
    if (scale == 0.0) {
      throw std::invalid_argument("Terrain pixel geotransform is singular.");
    }
    const glm::dmat2 scaled(column / scale, row / scale);
    if (std::abs(glm::determinant(scaled)) <= kGridEpsilon) {
      throw std::invalid_argument("Terrain pixel geotransform is singular.");
    }
    pixelFromProjected = glm::inverse(scaled) / scale;
    if (!finite(pixelFromProjected[0]) || !finite(pixelFromProjected[1])) {
      throw std::invalid_argument("Terrain pixel geotransform has an unrepresentable inverse.");
    }
  }

  [[nodiscard]] uint32_t vertex(uint32_t column, uint32_t row) const {
    return row * view.width + column;
  }

  [[nodiscard]] bool valid(uint32_t column, uint32_t row) const {
    const uint32_t index = vertex(column, row);
    return (view.valid.empty() || view.valid[index] != 0u) &&
           std::isfinite(view.elevations[index]);
  }

  [[nodiscard]] double height(uint32_t column, uint32_t row) const {
    return view.elevations[vertex(column, row)];
  }

  [[nodiscard]] glm::dvec2 projected(glm::dvec2 pixel) const {
    return {
        std::fma(projectedFromPixel[0].x, pixel.x,
                 std::fma(projectedFromPixel[1].x, pixel.y, offset.x)),
        std::fma(projectedFromPixel[0].y, pixel.x,
                 std::fma(projectedFromPixel[1].y, pixel.y, offset.y)),
    };
  }

  [[nodiscard]] glm::dvec2 pixel(glm::dvec2 coordinate) const {
    return pixelFromProjected * (coordinate - offset);
  }

  [[nodiscard]] glm::dvec2 snap(glm::dvec2 at, glm::dvec2 projectedAt) const {
    const auto coordinateMagnitude = (std::max)({std::abs(offset.x), std::abs(offset.y),
        std::abs(projectedAt.x), std::abs(projectedAt.y)});
    for (glm::length_t axis = 0; axis < 2; ++axis) {
      const double pixelMagnitude = (std::max)(
          std::abs(pixelFromProjected[0][axis]), std::abs(pixelFromProjected[1][axis]));
      const double tolerance = (std::min)(1e-4, KGridTolerance(coordinateMagnitude, pixelMagnitude));
      const double rounded = std::round(at[axis]);
      if (std::abs(at[axis] - rounded) <= tolerance)
        at[axis] = rounded;
    }
    return at;
  }

  [[nodiscard]] bool hasCells() const { return view.width >= 2u && view.height >= 2u; }

  [[nodiscard]] bool completeCell(uint32_t column, uint32_t row) const {
    return valid(column, row) && valid(column + 1u, row) &&
           valid(column, row + 1u) && valid(column + 1u, row + 1u);
  }

 private:
  [[nodiscard]] static double KGridTolerance(double coordinateMagnitude, double pixelMagnitude) {
    return (std::max)(kGridEpsilon, kGridEpsilon * coordinateMagnitude * pixelMagnitude);
  }
};

struct Planes {
  double a;
  glm::dvec2 firstSlope;
  glm::dvec2 secondSlope;
};

[[nodiscard]] inline Planes planes(const Grid& grid, uint32_t column, uint32_t row) {
  const auto a = grid.height(column, row);
  const auto b = grid.height(column + 1, row);
  const auto c = grid.height(column, row + 1);
  const auto d = grid.height(column + 1, row + 1);
  return {a, {b - a, d - b}, {d - c, c - a}};
}

[[nodiscard]] inline double evaluatePlane(double a, glm::dvec2 slope, glm::dvec2 at) {
  return std::fma(slope.x, at.x, std::fma(slope.y, at.y, a));
}

} // namespace container::geometry::detail

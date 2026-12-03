#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace container::util {

inline bool BoundedReviewSceneCoordinate(double value) {
  return std::isfinite(value) && std::abs(value) <= 1e12;
}

enum class ReviewScenePlacementIssue { None, InvalidAffine, DegenerateBasis };

inline ReviewScenePlacementIssue InspectReviewScenePlacement(const std::array<double, 16>& matrix) {
  if (!std::ranges::all_of(matrix, BoundedReviewSceneCoordinate) ||
      matrix[3] != 0.0 || matrix[7] != 0.0 || matrix[11] != 0.0 || matrix[15] != 1.0)
    return ReviewScenePlacementIssue::InvalidAffine;
  // Test the normalized basis so small and large uniform scales obey the
  // same parallelism tolerance.
  std::array<std::array<double, 3>, 3> basis;
  for (std::size_t i = 0; i < basis.size(); ++i) {
    const auto* column = matrix.data() + i * 4;
    const auto length = std::hypot(column[0], column[1], column[2]);
    if (length < 1e-12) return ReviewScenePlacementIssue::DegenerateBasis;
    for (std::size_t axis = 0; axis < basis[i].size(); ++axis) basis[i][axis] = column[axis] / length;
  }
  const auto& [a, b, c] = basis;
  const auto determinant = a[0] * (b[1] * c[2] - b[2] * c[1]) +
                           a[1] * (b[2] * c[0] - b[0] * c[2]) +
                           a[2] * (b[0] * c[1] - b[1] * c[0]);
  return std::abs(determinant) < 1e-12 ? ReviewScenePlacementIssue::DegenerateBasis : ReviewScenePlacementIssue::None;
}

} // namespace container::util

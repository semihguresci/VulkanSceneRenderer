#pragma once

#include "Container/geometry/DotBimLoader.h"

#include <cmath>
#include <optional>

#include <glm/gtc/matrix_transform.hpp>

namespace container::geometry::ifc::detail {

[[nodiscard]] inline bool finite(glm::dvec3 vector) {
  return std::isfinite(vector.x) && std::isfinite(vector.y) && std::isfinite(vector.z);
}

[[nodiscard]] inline bool affine(const glm::dmat4& matrix) {
  for (int column = 0; column < 4; ++column) {
    if (!finite(glm::dvec3(matrix[column])) || !std::isfinite(matrix[column].w) ||
        std::abs(matrix[column].w - (column == 3 ? 1.0 : 0.0)) > 1e-10)
      return false;
  }
  return true;
}

[[nodiscard]] inline bool rigid(const glm::dmat4& matrix) {
  if (!affine(matrix))
    return false;
  constexpr double tolerance = 1e-8;
  const glm::dmat3 rotation(matrix);
  const auto gram = glm::transpose(rotation) * rotation;
  for (int column = 0; column < 3; ++column)
    for (int row = 0; row < 3; ++row)
      if (std::abs(gram[column][row] - double(column == row)) > tolerance)
        return false;
  return std::abs(glm::determinant(rotation) - 1.0) <= tolerance;
}

[[nodiscard]] inline std::optional<double> metresPerImportedUnit(
    const dotbim::ModelUnitMetadata& units, double metresPerSourceUnit) {
  if (!units.hasEffectiveImportScale || !std::isfinite(units.effectiveImportScale) ||
      units.effectiveImportScale <= 0.0f)
    return std::nullopt;
  const double ratio = metresPerSourceUnit / units.effectiveImportScale;
  if (!std::isfinite(ratio) || ratio <= 0.0)
    return std::nullopt;
  return ratio;
}

[[nodiscard]] inline glm::dmat4 federationFromImported(
    const glm::dmat4& federationFromProjectMetres, double metresPerImportedUnit) {
  return glm::scale(federationFromProjectMetres, glm::dvec3(metresPerImportedUnit));
}

[[nodiscard]] inline glm::dmat4 federationFromDrawable(
    const glm::dmat4& federationFromImported, const dotbim::Element& drawable) {
  const auto& authored = drawable.authoredPlacement;
  return federationFromImported * (authored && authored->rendererWorldFromLocal
      ? *authored->rendererWorldFromLocal : glm::dmat4(drawable.transform));
}

} // namespace container::geometry::ifc::detail

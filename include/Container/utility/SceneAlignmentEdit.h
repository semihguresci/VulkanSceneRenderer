#pragma once

#include "Container/scene/GeometryAlignment.h"

#include <glm/geometric.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/matrix.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <string>

namespace container::scene {

// Validate an anchored world correction and return the one local transform
// to journal. The parent may be reflected or nonuniformly scaled.
[[nodiscard]] inline std::optional<glm::mat4> SceneAlignmentLocalTransform(
    const glm::mat4 &local, const glm::mat4 &parentWorld, const GeometryAlignmentResult &alignment,
    std::string &reason) {
  reason.clear();
  const auto reject = [&](const char *message) -> std::optional<glm::mat4> {
    reason = message;
    return std::nullopt;
  };
  const auto affine = [](const glm::mat4 &matrix) {
    for (int column = 0; column < 4; ++column) {
      for (int row = 0; row < 4; ++row)
        if (!std::isfinite(matrix[column][row])) return false;
      if (matrix[column][3] != (column == 3 ? 1.0f : 0.0f)) return false;
    }
    return true;
  };
  const auto normalColumns = [](const glm::dmat3 &basis) -> std::optional<glm::dmat3> {
    glm::dmat3 normalized(1.0);
    for (int column = 0; column < 3; ++column) {
      const double length = glm::length(basis[column]);
      if (!(length > 0.0) || !std::isfinite(length)) return std::nullopt;
      normalized[column] = basis[column] / length;
    }
    return normalized;
  };
  const auto orthogonal = [](const glm::dmat3 &basis, double tolerance) {
    const auto gram = glm::transpose(basis) * basis;
    for (int column = 0; column < 3; ++column)
      for (int row = 0; row < 3; ++row)
        if (!(std::abs(gram[column][row] - (column == row ? 1.0 : 0.0)) <= tolerance)) return false;
    return true;
  };
  constexpr double floatBasisTolerance = 16.0 * std::numeric_limits<float>::epsilon();
  constexpr double doubleBasisTolerance = 64.0 * std::numeric_limits<double>::epsilon();

  if (!affine(local)) return reject("The moving occurrence does not have a finite affine transform.");
  if (!affine(parentWorld)) return reject("The moving occurrence's parent is singular or non-affine.");
  const glm::dmat3 localBasis(local), parentBasis(parentWorld);
  const auto localAxes = normalColumns(localBasis);
  if (!localAxes || !orthogonal(*localAxes, floatBasisTolerance))
    return reject("The moving occurrence has shear or a zero local scale.");
  const auto parentAxes = normalColumns(parentBasis);
  if (!parentAxes || std::abs(glm::determinant(*parentAxes)) <= doubleBasisTolerance)
    return reject("The moving occurrence's parent is singular.");
  if (!orthogonal(alignment.rotation, doubleBasisTolerance) || glm::determinant(alignment.rotation) <= 0.0)
    return reject("The alignment did not produce a proper rigid rotation.");

  const glm::dmat3 inverseParent = glm::inverse(parentBasis);
  glm::dmat3 localRotation(1.0);
  if (alignment.rotation != glm::dmat3(1.0)) {
    // Preserve signed scale by rotating the original basis. Re-decomposition
    // of a reflected matrix could silently transfer a negative sign to another axis.
    const auto conjugated = inverseParent * alignment.rotation * parentBasis;
    if (!orthogonal(conjugated, floatBasisTolerance) || glm::determinant(conjugated) <= 0.0)
      return reject("This rotation would introduce local shear or change scale under the current parent.");
    localRotation = glm::mat3_cast(glm::normalize(glm::quat_cast(conjugated)));
  }

  const glm::dvec3 translation(local[3]);
  const glm::dvec3 worldOrigin = glm::dvec3(parentWorld[3]) + parentBasis * translation;
  const glm::dvec3 relative = inverseParent * (worldOrigin - alignment.movingAnchor);
  const glm::dvec3 displacement = inverseParent * (alignment.targetAnchor - alignment.movingAnchor) +
      (localRotation * relative - relative);
  glm::dmat4 placed(localRotation * localBasis);
  placed[3] = glm::dvec4(translation + displacement, 1.0);
  for (int column = 0; column < 4; ++column)
    for (int row = 0; row < 4; ++row)
      if (!(std::abs(placed[column][row]) <= std::numeric_limits<float>::max()))
        return reject("The aligned transform exceeds the editor's coordinate range.");

  const glm::mat4 result(placed);
  const glm::dmat3 resultBasis(result);
  for (int column = 0; column < 3; ++column) {
    const double scaleRatio = glm::length(resultBasis[column]) / glm::length(localBasis[column]);
    if (std::abs(scaleRatio - 1.0) > floatBasisTolerance)
      return reject("The editor cannot represent the original local scale at this rotation.");
  }
  return result;
}

}  // namespace container::scene

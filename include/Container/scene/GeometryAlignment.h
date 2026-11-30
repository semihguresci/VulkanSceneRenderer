#pragma once

#include <glm/mat3x3.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

#include <array>
#include <optional>

namespace container::scene {

enum class GeometryAlignmentMode { Point, Edge, Face };

struct GeometryAlignmentFeature {
  glm::dvec3 anchor{0.0};
  std::optional<std::array<glm::dvec3, 2>> worldEdge;
  std::optional<std::array<glm::dvec3, 3>> worldFace;
};

struct GeometryAlignmentResult {
  glm::dmat3 rotation{1.0};
  glm::dvec3 movingAnchor{0.0};
  glm::dvec3 targetAnchor{0.0};
  glm::dvec3 fixedAxis{0.0};
};

// Edge directions use world X, Y and Z to order the endpoints. Face normals
// follow triangle winding.
// The shortest rotation maps the moving direction to the fixed one, optionally
// reversed. Offset is signed in renderer units along the unchanged fixed axis.
// A 180-degree turn uses the world basis axis least aligned with the moving
// direction to choose a deterministic perpendicular roll axis (X, Y, Z on ties).
// Point alignment maps the two anchors by translation and ignores reversal and
// offset. Feature anchors represent the exact world points picked by the caller.
[[nodiscard]] std::optional<GeometryAlignmentResult> SolveGeometryAlignment(
    GeometryAlignmentMode mode, const GeometryAlignmentFeature &moving,
    const GeometryAlignmentFeature &fixed, bool reverse = false, double signedOffset = 0.0);

} // namespace container::scene

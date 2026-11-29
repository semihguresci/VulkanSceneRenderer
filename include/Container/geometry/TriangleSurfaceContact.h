#pragma once

#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>

namespace container::geometry {

using SurfaceTriangle = std::array<glm::dvec3, 3>;

namespace triangle_contact_detail {

using Triangle = SurfaceTriangle;

inline bool intersects(const Triangle &a, const Triangle &b, double tolerance) {
  const auto edges = [](const Triangle &triangle) {
    return std::array{triangle[1] - triangle[0], triangle[2] - triangle[1],
                      triangle[0] - triangle[2]};
  };
  const auto ea = edges(a), eb = edges(b);
  const auto na = glm::normalize(glm::cross(ea[0], ea[1]));
  const auto nb = glm::normalize(glm::cross(eb[0], eb[1]));
  const auto separated = [&](glm::dvec3 axis) {
    const double length = glm::length(axis);
    if (!(length > 0) || !std::isfinite(length))
      return false;
    axis /= length;
    const auto interval = [&](const Triangle &triangle) {
      return std::minmax({glm::dot(axis, triangle[0] - a[0]),
                          glm::dot(axis, triangle[1] - a[0]),
                          glm::dot(axis, triangle[2] - a[0])});
    };
    const auto [aMin, aMax] = interval(a);
    const auto [bMin, bMax] = interval(b);
    return aMax + tolerance < bMin || bMax + tolerance < aMin;
  };
  if (separated(na) || separated(nb))
    return false;
  // The in-plane edge normals cover coplanar pairs. For noncoplanar
  // triangles, the two face normals and edge cross products are sufficient.
  for (const auto &edgeA : ea) {
    if (separated(glm::cross(edgeA, na)))
      return false;
    for (const auto &edgeB : eb)
      if (separated(glm::cross(edgeA, edgeB)))
        return false;
  }
  return std::ranges::none_of(
      eb, [&](glm::dvec3 edge) { return separated(glm::cross(edge, nb)); });
}

struct Face {
  const Triangle &vertices;
  glm::dvec3 normal;
  Triangle inward;
};

inline Face face(const Triangle &vertices) {
  const auto normal = glm::normalize(
      glm::cross(vertices[1] - vertices[0], vertices[2] - vertices[0]));
  Triangle inward;
  for (size_t i = 0; i < vertices.size(); ++i)
    inward[i] =
        glm::cross(normal, glm::normalize(vertices[(i + 1) % 3] - vertices[i]));
  return {vertices, normal, inward};
}

inline double boundaryDistance(glm::dvec3 point, glm::dvec3 seam) {
  const double lengthSquared = glm::dot(seam, seam);
  if (lengthSquared > 0)
    point -= seam * std::clamp(glm::dot(point, seam) / lengthSquared, 0., 1.);
  return glm::length(point);
}

inline bool coplanarEdgeCrosses(glm::dvec3 a, glm::dvec3 b, const Face &target,
                         glm::dvec3 seam, double tolerance, double precision) {
  double first = 0, last = 1;
  for (size_t i = 0; i < target.vertices.size(); ++i) {
    const auto &origin = target.vertices[i], &inward = target.inward[i];
    double start = glm::dot(a - origin, inward);
    double end = glm::dot(b - origin, inward);
    if (std::abs(start) <= precision)
      start = 0;
    if (std::abs(end) <= precision)
      end = 0;
    if (start < 0 && end < 0)
      return false;
    if (start < 0)
      first = std::max(first, start / (start - end));
    if (end < 0)
      last = std::min(last, start / (start - end));
    if (first > last)
      return false;
  }
  // Distance to the shared point or segment is convex along the clipped edge.
  // Its extremes bound all contacts.
  return boundaryDistance(a + (b - a) * first, seam) > tolerance ||
         boundaryDistance(a + (b - a) * last, seam) > tolerance;
}

inline bool crossesFace(const Triangle &source, const Face &target, glm::dvec3 seam,
                 double tolerance, double precision) {
  const auto inside = [&](glm::dvec3 point) {
    for (size_t i = 0; i < target.vertices.size(); ++i)
      if (glm::dot(point - target.vertices[i], target.inward[i]) < -precision)
        return false;
    return true;
  };
  for (size_t i = 0; i < source.size(); ++i) {
    const auto &a = source[i], &b = source[(i + 1) % 3];
    const double da = glm::dot(a - target.vertices[0], target.normal);
    const double db = glm::dot(b - target.vertices[0], target.normal);
    if (std::abs(da) <= precision && std::abs(db) <= precision) {
      if (coplanarEdgeCrosses(a, b, target, seam, tolerance, precision))
        return true;
    } else if ((da <= 0 && db >= 0) || (da >= 0 && db <= 0)) {
      const auto point = a + (b - a) * (da / (da - db));
      if (boundaryDistance(point, seam) > tolerance && inside(point))
        return true;
    } else if ((std::abs(da) <= precision &&
                boundaryDistance(a, seam) > tolerance && inside(a)) ||
               (std::abs(db) <= precision &&
                boundaryDistance(b, seam) > tolerance && inside(b))) {
      return true;
    }
  }
  return false;
}

inline bool crossesSharedBoundary(Triangle a, Triangle b, std::span<const glm::dvec3> shared,
                                  double tolerance) {
  if (shared.size() == 3)
    return true;
  const auto origin = shared[0];
  const auto seam =
      shared.size() == 2 ? shared[1] - origin : glm::dvec3(0);
  double extent = 0;
  for (auto *triangle : {&a, &b})
    for (auto &point : *triangle) {
      point -= origin;
      extent = std::max(extent, glm::length(point));
    }
  const double precision = 64 * std::numeric_limits<double>::epsilon() * extent;
  tolerance = std::max(tolerance, 4 * precision);
  // Any intersection outside the shared simplex has an endpoint on one
  // triangle edge. Coplanar edges also cover a face contained in another.
  return crossesFace(a, face(b), seam, tolerance, precision) ||
         crossesFace(b, face(a), seam, tolerance, precision);
}

}  // namespace triangle_contact_detail

// A shared vertex or edge exempts only contact coincident with that simplex.
// Callers supply exact shared positions allowed by their own topology rules.
[[nodiscard]] inline bool HasTriangleSurfaceContact(
    const SurfaceTriangle &first, const SurfaceTriangle &second,
    std::span<const glm::dvec3> sharedBoundary, double tolerance) {
  return sharedBoundary.empty()
      ? triangle_contact_detail::intersects(first, second, tolerance)
      : triangle_contact_detail::crossesSharedBoundary(first, second, sharedBoundary, tolerance);
}

}  // namespace container::geometry

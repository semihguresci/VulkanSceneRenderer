#pragma once

#include "BimSectionIntersection.h"

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

namespace container::renderer::bim_drawing {

using Triangle = std::array<glm::dvec3, 3>;
using Edge = std::pair<std::size_t, std::size_t>;

struct PointLess {
  bool operator()(const glm::dvec3 &a, const glm::dvec3 &b) const {
    return std::tie(a.x, a.y, a.z) < std::tie(b.x, b.y, b.z);
  }
};

class EdgeVertices {
public:
  [[nodiscard]] Edge edge(const glm::dvec3 &a, const glm::dvec3 &b) {
    const std::size_t first = vertex(a);
    const std::size_t second = vertex(b);
    return std::minmax(first, second);
  }

  [[nodiscard]] const glm::dvec3 &point(std::size_t index) const {
    return points_[index];
  }
  [[nodiscard]] std::size_t size() const { return points_.size(); }

private:
  std::size_t vertex(const glm::dvec3 &point) {
    const auto [it, inserted] = indices_.try_emplace(point, points_.size());
    if (inserted) {
      points_.push_back(point);
    }
    return it->second;
  }

  // Both triangles on a mesh edge interpolate in the same order, so equality
  // joins the split without closing a nearby opening across a tolerance.
  std::map<glm::dvec3, std::size_t, PointLess> indices_;
  std::vector<glm::dvec3> points_;
};

class SectionContours {
public:
  SectionContours(glm::dvec4 plane, double distanceEpsilon)
      : plane_(plane), distanceEpsilon_(distanceEpsilon) {}

  void addTriangle(const Triangle &points) {
    const auto distance = [&](const glm::dvec3 &point) {
      return glm::dot(glm::dvec3{plane_}, point) + plane_.w;
    };
    const std::array<double, 3> distances{
        distance(points[0]), distance(points[1]), distance(points[2])};
    if (const auto crossing = triangleSectionSegment(
            points, distances, distanceEpsilon_,
            distanceEpsilon_ * distanceEpsilon_, true)) {
      edges_.insert(vertices_.edge((*crossing)[0], (*crossing)[1]));
    }
  }

  [[nodiscard]] std::size_t edgeCount() const { return edges_.size(); }

  template <typename Emit> void emit(Emit append) const {
    std::vector<std::vector<std::size_t>> adjacent(vertices_.size());
    for (const auto &[a, b] : edges_) {
      adjacent[a].push_back(b);
      adjacent[b].push_back(a);
    }
    std::set<Edge> visited;
    // A degree-two collinear vertex came from subdividing a straight face.
    // Stop at bends and junctions to preserve internal contours and openings.
    const auto extend = [&](std::size_t previous, std::size_t current) {
      while (adjacent[current].size() == 2u) {
        const auto &neighbors = adjacent[current];
        const std::size_t next = neighbors[0] == previous ? neighbors[1] : neighbors[0];
        const glm::dvec3 incoming = vertices_.point(current) - vertices_.point(previous);
        const glm::dvec3 outgoing = vertices_.point(next) - vertices_.point(current);
        const glm::dvec3 cross = glm::cross(incoming, outgoing);
        if (glm::dot(incoming, outgoing) <= 0.0 ||
            glm::dot(cross, cross) >
                1.0e-12 * glm::dot(incoming, incoming) * glm::dot(outgoing, outgoing) ||
            !visited.emplace(std::min(current, next), std::max(current, next)).second) {
          break;
        }
        previous = current;
        current = next;
      }
      return current;
    };
    for (const auto &[a, b] : edges_) {
      if (visited.emplace(a, b).second) {
        const std::size_t first = extend(b, a);
        const std::size_t last = extend(a, b);
        append(vertices_.point(first), vertices_.point(last));
      }
    }
  }

private:
  glm::dvec4 plane_;
  double distanceEpsilon_;
  EdgeVertices vertices_;
  std::set<Edge> edges_;
};

class SiteSectionProjection {
public:
  [[nodiscard]] static std::optional<SiteSectionProjection> make(
      glm::dvec2 startXZ, glm::dvec2 endXZ) {
    const glm::dvec2 delta = endXZ - startXZ;
    const double length = std::hypot(delta.x, delta.y);
    if (!std::isfinite(length) || length == 0.0) return std::nullopt;
    return SiteSectionProjection{startXZ, delta / length, length};
  }

  // Stations and side distances are relative to the line start, even when
  // the project origin is far from the cut. Height remains project Y.
  [[nodiscard]] glm::dvec3 project(glm::dvec3 position) const {
    const glm::dvec2 relative = glm::dvec2{position.x, position.z} - startXZ_;
    return {glm::dot(direction_, relative), position.y,
            glm::dot(glm::dvec2{-direction_.y, direction_.x}, relative)};
  }

  [[nodiscard]] bool mayIntersectSphere(glm::vec4 sphere) const {
    if (sphere.w <= 0.0f || !std::isfinite(sphere.w) ||
        !std::isfinite(sphere.x) || !std::isfinite(sphere.z)) return true;
    const auto center = project(glm::dvec3{sphere.x, 0.0, sphere.z});
    // Expand the float renderer bound to account for rounded world centres.
    const double padding = std::max({1.0f, std::abs(sphere.x), std::abs(sphere.z), sphere.w}) *
                           (16.0 * std::numeric_limits<float>::epsilon());
    const double radius = static_cast<double>(sphere.w) + padding;
    return std::abs(center.z) <= radius && center.x + radius >= 0.0 && center.x - radius <= length_;
  }

  [[nodiscard]] bool overlapsStationRange(const Triangle &triangle) const {
    return std::max({triangle[0].x, triangle[1].x, triangle[2].x}) >= 0.0 &&
           std::min({triangle[0].x, triangle[1].x, triangle[2].x}) <= length_;
  }

  [[nodiscard]] std::optional<std::array<glm::dvec2, 2>> clip(
      const glm::dvec3 &a, const glm::dvec3 &b) const {
    const auto [left, right] = a.x <= b.x ? std::pair{glm::dvec2{a}, glm::dvec2{b}}
                                        : std::pair{glm::dvec2{b}, glm::dvec2{a}};
    if (right.x < 0.0 || left.x > length_) return std::nullopt;
    glm::dvec2 clippedLeft = left;
    glm::dvec2 clippedRight = right;
    const double span = right.x - left.x;
    if (left.x < 0.0)
      clippedLeft = {0.0, std::lerp(left.y, right.y, -left.x / span)};
    if (right.x > length_)
      clippedRight = {length_, std::lerp(left.y, right.y, (length_ - left.x) / span)};
    if (clippedLeft == clippedRight) return std::nullopt;
    return std::array{clippedLeft, clippedRight};
  }

private:
  SiteSectionProjection(glm::dvec2 startXZ, glm::dvec2 direction, double length)
      : startXZ_(startXZ), direction_(direction), length_(length) {}

  glm::dvec2 startXZ_;
  glm::dvec2 direction_;
  double length_;
};

class ElevationEdges {
public:
  ElevationEdges(glm::dvec3 towardViewer, bool flipWinding)
      : towardViewer_(towardViewer), normalSign_(flipWinding ? -1.0 : 1.0) {}

  void addTriangle(const Triangle &points) {
    glm::dvec3 normal = glm::cross(points[1] - points[0], points[2] - points[0]);
    const double length = glm::length(normal);
    if (length == 0.0 || !std::isfinite(length)) {
      return;
    }
    normal *= normalSign_ / length;
    const bool facesViewer = glm::dot(normal, towardViewer_) > 1.0e-8;
    for (std::size_t from = 0; from < points.size(); ++from) {
      const std::size_t to = (from + 1u) % points.size();
      auto &edge = edges_[vertices_.edge(points[from], points[to])];
      if (edge.faces == 0u) {
        edge.normal = normal;
      }
      ++edge.faces;
      const double alignment = std::abs(glm::dot(normal, edge.normal));
      edge.crease |= alignment < 0.9396926207859084; // cos(20 degrees)
      edge.nonCoplanar |= alignment < 1.0 - 1.0e-8;
      edge.front |= facesViewer;
      edge.back |= !facesViewer;
    }
  }

  template <typename Emit> void emit(Emit append) const {
    for (const auto &[endpoints, edge] : edges_) {
      if (edge.faces == 1u ||
          (edge.front && (edge.crease || (edge.back && edge.nonCoplanar)))) {
        append(vertices_.point(endpoints.first), vertices_.point(endpoints.second));
      }
    }
  }

  // For a camera-independent comparison wireframe, omit the diagonals
  // introduced when a planar face was triangulated.
  template <typename Emit> void emitFeatureEdges(Emit append) const {
    for (const auto &[endpoints, edge] : edges_) {
      if (edge.faces != 2u || edge.nonCoplanar)
        append(vertices_.point(endpoints.first), vertices_.point(endpoints.second));
    }
  }

private:
  struct FaceAdjacency {
    glm::dvec3 normal{0.0};
    std::size_t faces{};
    bool crease{};
    bool nonCoplanar{};
    bool front{};
    bool back{};
  };

  glm::dvec3 towardViewer_;
  double normalSign_;
  EdgeVertices vertices_;
  std::map<Edge, FaceAdjacency> edges_;
};

} // namespace container::renderer::bim_drawing

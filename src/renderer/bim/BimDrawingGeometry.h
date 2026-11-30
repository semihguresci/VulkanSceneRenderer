#pragma once

#include "BimSectionIntersection.h"

#include <glm/vec3.hpp>
#include <glm/vec4.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <map>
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

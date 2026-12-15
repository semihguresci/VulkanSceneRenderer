#pragma once

#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <glm/geometric.hpp>
#include <manifold/manifold.h>
#include <span>
#include <stop_token>
#include <vector>

namespace container::geometry::ifc::detail {

// An almost flush cutter can leave two opposing sheets connected to an
// otherwise good solid. They survive volume checks and may use completely
// different diagonals. Cancel their overlap only when emitting display
// triangles. Never modify the solid used by subsequent Boolean operations.
class IfcBooleanDisplay {
  using Point = glm::dvec3;
  using Triangle = std::array<Point, 3>;
  using Polygon = std::vector<Point>;

  struct Bounds {
    Point low, high;

    explicit Bounds(const Triangle &t)
        : low(glm::min(t[0], glm::min(t[1], t[2]))),
          high(glm::max(t[0], glm::max(t[1], t[2]))) {}

    bool overlaps(const Bounds &b, double tolerance) const {
      return !glm::any(glm::greaterThan(low, b.high + tolerance)) &&
             !glm::any(glm::greaterThan(b.low, high + tolerance));
    }
  };
  struct Node {
    Bounds bounds;
    size_t index;
    uint32_t origin;
  };

  const manifold::MeshGL64 &mesh_;
  double tolerance_;
  std::stop_token stop_;
  std::vector<Node> nodes_;

  Triangle triangle(size_t index) const {
    Triangle result;
    for (size_t j = 0; j < 3; ++j) {
      const size_t v = mesh_.triVerts[index + j] * mesh_.numProp;
      result[j] = {mesh_.vertProperties[v], mesh_.vertProperties[v + 1],
                   mesh_.vertProperties[v + 2]};
    }
    return result;
  }

  // Store each subtree's box at its median so queries skip distant faces.
  void build(std::span<Node> nodes) {
    if (nodes.size() < 2)
      return;
    container::util::checkModelImportCancellation(stop_);
    Bounds box = nodes.front().bounds;
    for (const auto &node : nodes) {
      box.low = glm::min(box.low, node.bounds.low);
      box.high = glm::max(box.high, node.bounds.high);
    }
    const Point span = box.high - box.low;
    int axis = span.x > span.y ? 0 : 1;
    if (span.z > span[axis])
      axis = 2;
    const size_t mid = nodes.size() / 2;
    std::ranges::nth_element(nodes, nodes.begin() + mid, {},
                             [axis](const Node &n) {
                               return n.bounds.low[axis] + n.bounds.high[axis];
                             });
    nodes[mid].bounds = box;
    build(nodes.first(mid));
    build(nodes.subspan(mid + 1));
  }

  static Point normal(const Triangle &t) {
    const Point n = glm::cross(t[1] - t[0], t[2] - t[0]);
    const double length = glm::length(n);
    return length > 0. ? n / length : Point(0.);
  }

  // Split a convex polygon by the three edge planes of the opposing face.
  // Keep the outside pieces in source winding. If the intersection is empty
  // keep the input untouched, avoiding tessellation changes at shared edges.
  void subtract(const Triangle &cut, Point n,
                std::vector<Polygon> &pieces) const {
    std::vector<Polygon> result;
    for (auto &piece : pieces) {
      const size_t before = result.size();
      auto inside = piece;
      for (size_t i = 0; i < 3 && inside.size() >= 3; ++i) {
        const auto inward =
            glm::normalize(glm::cross(n, cut[(i + 1) % 3] - cut[i]));
        const auto distance = [&](Point p) {
          const double d = glm::dot(p - cut[i], inward);
          return std::abs(d) <= tolerance_ * 1.e-6 ? 0. : d;
        };
        Polygon outside, remainder;
        Point a = inside.back();
        double da = distance(a);
        for (Point b : inside) {
          const double db = distance(b);
          if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            const Point x = a + (b - a) * (da / (da - db));
            outside.push_back(x);
            remainder.push_back(x);
          }
          if (db <= 0)
            outside.push_back(b);
          if (db >= 0)
            remainder.push_back(b);
          a = b;
          da = db;
        }
        if (outside.size() >= 3)
          result.push_back(std::move(outside));
        inside = std::move(remainder);
      }
      // The overlap must be behind the other outward face. Two sides
      // facing each other across an empty gap are both visible surfaces.
      if (inside.size() < 3 || std::ranges::any_of(inside, [&](Point p) {
            return glm::dot(p - cut[0], n) > tolerance_ * 1.e-6;
          })) {
        result.resize(before);
        result.push_back(std::move(piece));
      }
    }
    pieces = std::move(result);
  }

public:
  IfcBooleanDisplay(const manifold::MeshGL64 &mesh, double tolerance,
                    std::stop_token stop)
      : mesh_(mesh), tolerance_(tolerance), stop_(stop) {
    if (!(tolerance_ > 0.) || mesh.runOriginalID.size() < 2)
      return;
    nodes_.reserve(mesh.triVerts.size() / 3);
    for (size_t run = 0; run < mesh.runOriginalID.size(); ++run) {
      for (size_t i = mesh.runIndex[run]; i < mesh.runIndex[run + 1]; i += 3) {
        if (i % 3072 == 0)
          container::util::checkModelImportCancellation(stop_);
        nodes_.push_back({Bounds(triangle(i)), i, mesh.runOriginalID[run]});
      }
    }
    build(nodes_);
  }

  void emit(size_t index, uint32_t origin, const auto &output) const {
    const auto face = triangle(index);
    if (nodes_.empty())
      return output(face);
    const auto n = normal(face);
    const Bounds box(face);
    const auto onPlane = [&](const Triangle &t, Point p, Point normal) {
      return std::ranges::all_of(t, [&](Point q) {
        return std::abs(glm::dot(q - p, normal)) <= tolerance_;
      });
    };
    std::vector<Polygon> pieces;
    bool clipped = false;
    const auto visit = [&](auto &self, std::span<const Node> nodes) -> void {
      if (nodes.empty() || (clipped && pieces.empty()))
        return;
      const size_t mid = nodes.size() / 2;
      const auto &node = nodes[mid];
      if (!box.overlaps(node.bounds, tolerance_))
        return;
      // Do not collapse the two sides of an authored thin operand.
      if (node.origin != origin) {
        const auto other = triangle(node.index);
        if (box.overlaps(Bounds(other), tolerance_) &&
            onPlane(other, face[0], n)) {
          const auto m = normal(other);
          if (glm::dot(n, m) < -0.999999 && onPlane(face, other[0], m)) {
            if (!clipped)
              pieces.emplace_back(face.begin(), face.end());
            clipped = true;
            subtract(other, m, pieces);
          }
        }
      }
      self(self, nodes.first(mid));
      self(self, nodes.subspan(mid + 1));
    };
    visit(visit, nodes_);
    if (!clipped)
      return output(face);
    for (const auto &p : pieces)
      for (size_t j = 2; j < p.size(); ++j)
        output(Triangle{p.front(), p[j - 1], p[j]});
  }
};

} // namespace container::geometry::ifc::detail

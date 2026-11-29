#include "Container/renderer/bim/MeasurementSolidIntersection.h"

#include "Container/geometry/TriangleSurfaceContact.h"
#include "Container/renderer/bim/BimSolidBounds.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <tuple>
#include <vector>

namespace container::renderer {
namespace {

constexpr double kRelativePrecision = 64.0 * std::numeric_limits<double>::epsilon();

using Bounds = detail::BimSolidBounds;

double ContactTolerance(const Bounds& first, const Bounds& second) {
  const auto extent = glm::max(first.max - first.min, second.max - second.min);
  return kRelativePrecision * std::max({extent.x, extent.y, extent.z});
}

bool BoundsOverlap(const Bounds& first, const Bounds& second, double tolerance) {
  for (int axis = 0; axis < 3; ++axis) {
    if (first.min[axis] - second.max[axis] > tolerance ||
        second.min[axis] - first.max[axis] > tolerance) return false;
  }
  return true;
}

struct FaceBounds {
  Bounds bounds;
  glm::dvec3 center;
  size_t index{};
};

struct Node {
  Bounds bounds;
  size_t begin{};
  size_t end{};
  std::array<size_t, 2> children{};

  [[nodiscard]] size_t count() const { return end - begin; }
  [[nodiscard]] bool leaf() const { return children[0] == children[1]; }
};

class ContactTree {
public:
  explicit ContactTree(std::span<const MeasurementSolidTriangle> triangles) : triangles_(triangles) {
    faces_.reserve(triangles.size());
    for (size_t i = 0; i < triangles.size(); ++i) {
      Bounds box;
      for (const auto& point : triangles[i].points) box.Include(point);
      faces_.push_back({box, box.Center(), i});
    }
    if (!faces_.empty()) build(0, faces_.size());
  }

  [[nodiscard]] std::optional<MeasurementSolidContact> selfContact() const {
    if (nodes_.empty()) return std::nullopt;
    return checkSelf(0);
  }

  [[nodiscard]] std::optional<MeasurementSolidContact> contact(const ContactTree& other) const {
    if (nodes_.empty() || other.nodes_.empty()) return std::nullopt;
    return checkNodes(0, other, 0);
  }

private:
  size_t build(size_t begin, size_t end) {
    Node node{.begin = begin, .end = end};
    Bounds centers;
    for (size_t i = begin; i < end; ++i) {
      node.bounds.Include(faces_[i].bounds.min);
      node.bounds.Include(faces_[i].bounds.max);
      centers.Include(faces_[i].center);
    }
    const size_t index = nodes_.size();
    nodes_.push_back(node);
    if (node.count() <= 8) return index;

    const auto extent = centers.max - centers.min;
    int axis = extent.y > extent.x ? 1 : 0;
    if (extent.z > extent[axis]) axis = 2;
    const auto middle = begin + node.count() / 2;
    std::nth_element(faces_.begin() + begin, faces_.begin() + middle, faces_.begin() + end,
                     [axis](const FaceBounds& first, const FaceBounds& second) {
                       return std::tie(first.center[axis], first.index) <
                              std::tie(second.center[axis], second.index);
                     });
    const size_t left = build(begin, middle);
    const size_t right = build(middle, end);
    nodes_[index].children = {left, right};
    return index;
  }

  [[nodiscard]] std::optional<MeasurementSolidContact> checkSelf(size_t index) const {
    const auto& node = nodes_[index];
    if (node.leaf()) return checkLeaves(node, *this, node);
    for (const auto child : node.children) {
      if (const auto contact = checkSelf(child)) return contact;
    }
    return checkNodes(node.children[0], *this, node.children[1]);
  }

  [[nodiscard]] std::optional<MeasurementSolidContact> checkNodes(
      size_t first, const ContactTree& other, size_t second) const {
    const auto& a = nodes_[first];
    const auto& b = other.nodes_[second];
    if (!BoundsOverlap(a.bounds, b.bounds, ContactTolerance(a.bounds, b.bounds))) return std::nullopt;
    if (a.leaf() && b.leaf()) return checkLeaves(a, other, b);

    if (b.leaf() || (!a.leaf() && a.count() >= b.count())) {
      for (const auto child : a.children) {
        if (const auto contact = checkNodes(child, other, second)) return contact;
      }
    } else {
      for (const auto child : b.children) {
        if (const auto contact = checkNodes(first, other, child)) return contact;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] std::optional<MeasurementSolidContact> checkLeaves(
      const Node& a, const ContactTree& other, const Node& b) const {
    for (size_t i = a.begin; i < a.end; ++i) {
      for (size_t j = &a == &b ? i + 1 : b.begin; j < b.end; ++j) {
        const auto& first = faces_[i];
        const auto& second = other.faces_[j];
        const double tolerance = ContactTolerance(first.bounds, second.bounds);
        if (!BoundsOverlap(first.bounds, second.bounds, tolerance)) continue;
        const auto& x = triangles_[first.index];
        const auto& y = other.triangles_[second.index];
        std::array<glm::dvec3, 3> shared;
        size_t count = 0;
        if (this == &other && x.shell == y.shell) {
          for (size_t k = 0; k < x.vertexIds.size(); ++k) {
            const auto match = std::ranges::find(y.vertexIds, x.vertexIds[k]);
            if (match != y.vertexIds.end() && x.points[k] == y.points[match - y.vertexIds.begin()])
              shared[count++] = x.points[k];
          }
        }
        if (geometry::HasTriangleSurfaceContact(x.points, y.points, std::span(shared).first(count), tolerance)) {
          if (this == &other && first.index > second.index) return MeasurementSolidContact{second.index, first.index};
          return MeasurementSolidContact{first.index, second.index};
        }
      }
    }
    return std::nullopt;
  }

  std::span<const MeasurementSolidTriangle> triangles_;
  std::vector<FaceBounds> faces_;
  std::vector<Node> nodes_;
};

}  // namespace

std::optional<MeasurementSolidContact> FindMeasurementSolidContact(
    std::span<const MeasurementSolidTriangle> triangles) {
  return ContactTree(triangles).selfContact();
}

std::optional<MeasurementSolidContact> FindMeasurementSolidContact(
    std::span<const MeasurementSolidTriangle> first,
    std::span<const MeasurementSolidTriangle> second) {
  return ContactTree(first).contact(ContactTree(second));
}

std::optional<bool> IsPointInsideMeasurementShell(
    glm::dvec3 point, std::span<const MeasurementSolidTriangle> orientedShell) {
  if (orientedShell.empty()) return std::nullopt;
  double sum = 0.0, rounding = 0.0;
  for (const auto& triangle : orientedShell) {
    std::array<glm::dvec3, 3> directions;
    for (size_t i = 0; i < directions.size(); ++i) {
      const auto delta = triangle.points[i] - point;
      const double length = std::hypot(delta.x, delta.y, delta.z);
      if (!(length > 0.0) || !std::isfinite(length)) return std::nullopt;
      directions[i] = delta / length;
    }
    const auto& [a, b, c] = directions;
    const double sine = glm::dot(a, glm::cross(b, c));
    const double cosine = 1.0 + glm::dot(a, b) + glm::dot(b, c) + glm::dot(c, a);
    // A point on a triangle makes its signed angle approach either ±2π.
    if (std::abs(sine) <= kRelativePrecision && cosine <= kRelativePrecision) return std::nullopt;
    const double term = 2.0 * std::atan2(sine, cosine) - rounding;
    const double next = sum + term;
    rounding = (next - sum) - term;
    sum = next;
  }
  const double winding = std::abs(sum);
  if (winding < std::numbers::pi) return false;
  if (std::abs(winding - 4.0 * std::numbers::pi) < std::numbers::pi) return true;
  return std::nullopt;
}

}  // namespace container::renderer

#include "IfcSectionedMeshValidation.h"

#include "Container/geometry/TriangleSurfaceContact.h"
#include "Container/utility/ModelImportCancellation.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include <glm/common.hpp>

namespace container::geometry::ifc::detail {
namespace {

using Triangle = std::array<glm::dvec3, 3>;

struct Bounds {
  glm::dvec3 low, high;
  size_t index;
};

Bounds bounds(const Triangle &triangle, size_t index) {
  return {glm::min(triangle[0], glm::min(triangle[1], triangle[2])),
          glm::max(triangle[0], glm::max(triangle[1], triangle[2])), index};
}

bool overlaps(const Bounds &a, const Bounds &b, double tolerance) {
  for (unsigned axis = 0; axis < 3; ++axis)
    if (a.low[axis] > b.high[axis] + tolerance ||
        b.low[axis] > a.high[axis] + tolerance)
      return false;
  return true;
}

struct SharedBoundary {
  Triangle vertices{};
  size_t count = 0;
};

SharedBoundary sharedBoundary(const Triangle &a, const Triangle &b) {
  SharedBoundary shared;
  for (const auto &point : a)
    if (std::ranges::find(b, point) != b.end())
      shared.vertices[shared.count++] = point;
  return shared;
}

} // namespace

void validateIfcMiterMesh(std::span<const Triangle> triangles,
                          std::span<const size_t> rows, double tolerance,
                          std::stop_token stop) {
  if (rows.size() != triangles.size())
    throw std::logic_error("Sectioned miter triangle rows are incomplete");
  if (triangles.empty())
    return;
  std::vector<Bounds> boxes;
  boxes.reserve(triangles.size());
  auto overall = bounds(triangles.front(), 0);
  for (size_t i = 0; i < triangles.size(); ++i) {
    auto box = bounds(triangles[i], i);
    overall.low = glm::min(overall.low, box.low);
    overall.high = glm::max(overall.high, box.high);
    boxes.push_back(box);
  }
  const auto extent = overall.high - overall.low;
  unsigned axis = 0;
  for (unsigned i : {1u, 2u})
    if (extent[i] > extent[axis])
      axis = i;
  std::ranges::sort(boxes, {},
                    [axis](const Bounds &box) { return box.low[axis]; });
  size_t checks = 0;
  constexpr size_t maxChecks = 8'000'000;
  for (size_t i = 0; i < boxes.size(); ++i) {
    if (i % 256 == 0)
      container::util::checkModelImportCancellation(stop);
    const auto &a = boxes[i];
    for (size_t j = i + 1;
         j < boxes.size() && boxes[j].low[axis] <= a.high[axis] + tolerance;
         ++j) {
      if (++checks % 4096 == 0)
        container::util::checkModelImportCancellation(stop);
      if (checks > maxChecks)
        throw std::runtime_error(
            "Sectioned miter triangle overlap budget exceeded");
      const auto &b = boxes[j];
      if (!overlaps(a, b, tolerance))
        continue;
      const auto &pa = triangles[a.index], &pb = triangles[b.index];
      const auto rowA = rows[a.index], rowB = rows[b.index];
      const size_t rowsApart = std::max(rowA, rowB) - std::min(rowA, rowB);
      // Neighboring triangles can share evaluated vertices across an exact
      // seam, including more than one collapsed transverse profile strip.
      const auto shared =
          rowsApart <= 1 ? sharedBoundary(pa, pb) : SharedBoundary{};
      const auto allowed = std::span(shared.vertices).first(shared.count);
      const bool crossing = HasTriangleSurfaceContact(pa, pb, allowed, tolerance);
      if (crossing)
        throw std::runtime_error(
            "Sectioned miter surface intersects itself between mesh rows " +
            std::to_string(rowA) + " and " + std::to_string(rowB));
    }
  }
}

} // namespace container::geometry::ifc::detail

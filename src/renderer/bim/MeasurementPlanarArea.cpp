#include "Container/renderer/bim/MeasurementPlanarArea.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <optional>
#include <tuple>
#include <utility>

#include <mapbox/earcut.hpp>

namespace container::renderer {
namespace {

constexpr double kCoplanarityRatio = 1e-6;
constexpr double kClosureRatio = 1e-9;
constexpr size_t kNoIndex = std::numeric_limits<size_t>::max();

using Point2 = std::array<double, 2>;
using Loop2 = std::vector<Point2>;

struct PlaneFrame {
  glm::dvec3 origin;
  glm::dvec3 u{1.0, 0.0, 0.0};
  glm::dvec3 v{0.0, 1.0, 0.0};
  glm::dvec3 normal{0.0, 0.0, 1.0};
  double extent{};
};

bool IsFinite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

std::optional<glm::length_t> NormalAxis(MeasurementAreaPlane plane) {
  switch (plane) {
  case MeasurementAreaPlane::XY: return 2;
  case MeasurementAreaPlane::XZ: return 1;
  case MeasurementAreaPlane::YZ: return 0;
  case MeasurementAreaPlane::AsDrawn: return std::nullopt;
  }
  return std::nullopt;
}

glm::dvec3 LocalPoint(glm::dvec3 point, glm::dvec3 origin,
                      std::optional<glm::length_t> omitAxis) {
  if (omitAxis) {
    point[*omitAxis] = origin[*omitAxis];
  }
  return point - origin;
}

std::optional<PlaneFrame> MakePlaneFrame(std::span<const glm::dvec3> outer,
                                         std::optional<glm::length_t> axis) {
  PlaneFrame frame{.origin = outer.front()};
  glm::dvec3 longest(0.0);
  for (const glm::dvec3 point : outer) {
    const glm::dvec3 delta = LocalPoint(point, frame.origin, axis);
    const double length = std::hypot(delta.x, delta.y, delta.z);
    if (!std::isfinite(length)) {
      return std::nullopt;
    }
    if (length > frame.extent) {
      frame.extent = length;
      longest = delta;
    }
  }
  if (frame.extent <= 0.0) {
    return std::nullopt;
  }

  if (axis) {
    // Keep the two named world axes in ascending order, through outer[0].
    frame.u = glm::dvec3(0.0);
    frame.v = glm::dvec3(0.0);
    frame.u[*axis == 0 ? 1 : 0] = 1.0;
    frame.v[*axis == 2 ? 1 : 2] = 1.0;
    frame.normal = glm::cross(frame.u, frame.v);
    return frame;
  }

  frame.u = longest / frame.extent;
  glm::dvec3 largestNormal(0.0);
  double normalLengthSquared = 0.0;
  for (const glm::dvec3 point : outer) {
    const glm::dvec3 normalized = (point - frame.origin) / frame.extent;
    const glm::dvec3 candidate = glm::cross(frame.u, normalized);
    const double lengthSquared = glm::dot(candidate, candidate);
    if (lengthSquared > normalLengthSquared) {
      normalLengthSquared = lengthSquared;
      largestNormal = candidate;
    }
  }
  // A longest baseline with the most separated outer vertex supplies a
  // stable plane even when a self-crossing ring has zero signed area.
  if (normalLengthSquared <= kClosureRatio * kClosureRatio) {
    return std::nullopt;
  }
  frame.normal = largestNormal / std::sqrt(normalLengthSquared);
  frame.v = glm::cross(frame.normal, frame.u);
  return frame;
}

double Distance(Point2 a, Point2 b) {
  return std::hypot(b[0] - a[0], b[1] - a[1]);
}

double Turn(Point2 a, Point2 b, Point2 c) {
  return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
}

int Orientation(Point2 a, Point2 b, Point2 c) {
  const double tolerance = Distance(a, b) * kClosureRatio;
  const double cross = Turn(a, b, c);
  if (cross > tolerance) {
    return 1;
  }
  return cross < -tolerance ? -1 : 0;
}

bool WithinEdgeBounds(Point2 point, Point2 a, Point2 b) {
  return point[0] >= std::min(a[0], b[0]) - kClosureRatio &&
         point[0] <= std::max(a[0], b[0]) + kClosureRatio &&
         point[1] >= std::min(a[1], b[1]) - kClosureRatio &&
         point[1] <= std::max(a[1], b[1]) + kClosureRatio;
}

bool EdgesIntersect(Point2 a, Point2 b, Point2 c, Point2 d) {
  const int abc = Orientation(a, b, c);
  const int abd = Orientation(a, b, d);
  const int cda = Orientation(c, d, a);
  const int cdb = Orientation(c, d, b);
  return (abc * abd < 0 && cda * cdb < 0) ||
         (abc == 0 && WithinEdgeBounds(c, a, b)) ||
         (abd == 0 && WithinEdgeBounds(d, a, b)) ||
         (cda == 0 && WithinEdgeBounds(a, c, d)) ||
         (cdb == 0 && WithinEdgeBounds(b, c, d));
}

size_t Next(size_t index, size_t count) {
  return (index + 1u) % count;
}

std::optional<size_t> SelfIntersection(std::span<const Point2> ring) {
  for (size_t i = 0; i < ring.size(); ++i) {
    const size_t next = Next(i, ring.size());
    const auto &a = ring[i];
    const auto &b = ring[next];
    const auto &c = ring[Next(next, ring.size())];
    if (Orientation(a, b, c) == 0 &&
        (b[0] - a[0]) * (c[0] - b[0]) + (b[1] - a[1]) * (c[1] - b[1]) < 0.0) {
      return next; // Adjacent collinear segments double back and overlap.
    }
    for (size_t j = i + 1; j < ring.size(); ++j) {
      const size_t end = Next(j, ring.size());
      if (j != next && end != i && EdgesIntersect(a, b, ring[j], ring[end])) {
        return j;
      }
    }
  }
  return std::nullopt;
}

std::optional<size_t> IntersectingEdge(std::span<const Point2> first,
                                       std::span<const Point2> second) {
  for (size_t j = 0; j < second.size(); ++j) {
    const Point2 c = second[j];
    const Point2 d = second[Next(j, second.size())];
    for (size_t i = 0; i < first.size(); ++i) {
      if (EdgesIntersect(first[i], first[Next(i, first.size())], c, d)) {
        return j;
      }
    }
  }
  return std::nullopt;
}

bool ContainsPoint(std::span<const Point2> ring, Point2 point) {
  bool inside = false;
  Point2 previous = ring.back();
  for (const Point2 current : ring) {
    if ((current[1] > point[1]) != (previous[1] > point[1])) {
      const double crossing = std::lerp(previous[0], current[0],
          (point[1] - previous[1]) / (current[1] - previous[1]));
      if (point[0] < crossing) {
        inside = !inside;
      }
    }
    previous = current;
  }
  return inside;
}

double Area(std::span<const Point2> ring) {
  double twiceArea = 0.0;
  for (size_t i = 1; i + 1 < ring.size(); ++i) {
    twiceArea += Turn(ring.front(), ring[i], ring[i + 1]);
  }
  return std::abs(twiceArea) * 0.5;
}

double Perimeter(std::span<const Point2> ring) {
  double length = 0.0;
  for (size_t i = 0; i < ring.size(); ++i) {
    length += Distance(ring[i], ring[Next(i, ring.size())]);
  }
  return length;
}

glm::dvec3 Lift(const PlaneFrame &frame, Point2 point) {
  return frame.origin + frame.extent * (frame.u * point[0] + frame.v * point[1]);
}

bool FillPlanarLoops(PlanarAreaResult &result, const PlaneFrame &frame,
                     const std::vector<Loop2> &loops, double normalizedArea,
                     double normalizedOuterArea) {
  // Earcut numbers vertices by the concatenated rings, in their input order.
  constexpr size_t maxEarcutIndex = std::numeric_limits<uint32_t>::max() >> 1;
  size_t pointCount = 0;
  for (const auto &loop : loops) {
    if (loop.size() > maxEarcutIndex - pointCount) {
      return false;
    }
    pointCount += loop.size();
  }

  const auto indices = mapbox::earcut<uint32_t>(loops);
  if (indices.empty() || indices.size() % 3u != 0u) {
    return false;
  }
  std::vector<Point2> flat;
  std::vector<glm::dvec3> world;
  flat.reserve(pointCount);
  world.reserve(pointCount);
  result.planarLoops.reserve(loops.size());
  for (const auto &loop : loops) {
    auto &worldLoop = result.planarLoops.emplace_back();
    worldLoop.reserve(loop.size());
    for (const Point2 point : loop) {
      const glm::dvec3 lifted = Lift(frame, point);
      if (!IsFinite(lifted)) {
        return false;
      }
      worldLoop.push_back(lifted);
      flat.push_back(point);
      world.push_back(lifted);
    }
  }

  double filledArea = 0.0;
  result.fillTriangles.reserve(indices.size() / 3u);
  for (size_t i = 0; i < indices.size(); i += 3) {
    const uint32_t a = indices[i];
    uint32_t b = indices[i + 1];
    uint32_t c = indices[i + 2];
    if (a >= flat.size() || b >= flat.size() || c >= flat.size()) {
      return false;
    }
    const double twiceArea = Turn(flat[a], flat[b], flat[c]);
    if (twiceArea == 0.0) {
      continue;
    }
    if (twiceArea < 0.0) {
      std::swap(b, c);
    }
    filledArea += std::abs(twiceArea) * 0.5;
    result.fillTriangles.push_back({world[a], world[b], world[c]});
  }
  // Match the area of the displayed fill against the independent polygon
  // amount before publishing. The relative term matches the IFC fill check.
  constexpr double rounding = 64.0 * std::numeric_limits<double>::epsilon();
  return !result.fillTriangles.empty() && std::isfinite(filledArea) &&
      std::abs(filledArea - normalizedArea) <= normalizedArea * 1e-7 +
                                              normalizedOuterArea * rounding;
}

} // namespace

PlanarAreaResult CalculateMeasurementPlanarArea(
    std::span<const std::span<const glm::dvec3>> loops, MeasurementAreaPlane plane) {
  double coplanarityTolerance = 0.0;
  double closureTolerance = 0.0;
  const auto fail = [&](PlanarAreaError error, size_t loop = kNoIndex, size_t vertex = kNoIndex) {
    return PlanarAreaResult{.error = error, .offendingLoop = loop, .offendingVertex = vertex,
                            .coplanarityTolerance = coplanarityTolerance,
                            .closureTolerance = closureTolerance};
  };
  if (loops.empty()) {
    return fail(PlanarAreaError::InsufficientPoints, 0);
  }
  for (size_t loop = 0; loop < loops.size(); ++loop) {
    if (loops[loop].size() < 3u) {
      return fail(PlanarAreaError::InsufficientPoints, loop);
    }
    for (size_t vertex = 0; vertex < loops[loop].size(); ++vertex) {
      if (!IsFinite(loops[loop][vertex])) {
        return fail(PlanarAreaError::NonFinitePoint, loop, vertex);
      }
    }
  }

  const auto axis = NormalAxis(plane);
  const auto frame = MakePlaneFrame(loops.front(), axis);
  if (!frame) {
    return fail(PlanarAreaError::DegenerateLoop, 0);
  }
  coplanarityTolerance = axis ? 0.0 : frame->extent * kCoplanarityRatio;
  closureTolerance = frame->extent * kClosureRatio;

  std::vector<Loop2> normalizedLoops;
  normalizedLoops.reserve(loops.size());
  std::vector<double> lengths;
  lengths.reserve(loops.size());
  double outerArea = 0.0;
  double normalizedArea = 0.0;
  for (size_t loop = 0; loop < loops.size(); ++loop) {
    auto &normalized = normalizedLoops.emplace_back();
    normalized.reserve(loops[loop].size());
    for (size_t vertex = 0; vertex < loops[loop].size(); ++vertex) {
      const glm::dvec3 relative = LocalPoint(loops[loop][vertex], frame->origin, axis) /
                                 frame->extent;
      if (!IsFinite(relative)) {
        return fail(PlanarAreaError::NonFinitePoint, loop, vertex);
      }
      if (!axis && std::abs(glm::dot(relative, frame->normal)) > kCoplanarityRatio) {
        return fail(PlanarAreaError::OffPlane, loop, vertex);
      }
      normalized.push_back({glm::dot(relative, frame->u), glm::dot(relative, frame->v)});
    }
    if (Distance(normalized.front(), normalized.back()) <= kClosureRatio) {
      normalized.pop_back();
    }
    if (normalized.size() < 3u) {
      return fail(PlanarAreaError::InsufficientPoints, loop);
    }
    for (size_t vertex = 0; vertex < normalized.size(); ++vertex) {
      if (Distance(normalized[vertex], normalized[Next(vertex, normalized.size())]) <= kClosureRatio) {
        return fail(PlanarAreaError::DegenerateLoop, loop, vertex);
      }
    }
    if (const auto crossing = SelfIntersection(normalized)) {
      return fail(PlanarAreaError::SelfIntersection, loop, *crossing);
    }
    const double area = Area(normalized);
    if (!std::isfinite(area) || area <= 0.0) {
      return fail(PlanarAreaError::DegenerateLoop, loop);
    }
    const double length = Perimeter(normalized) * frame->extent;
    if (!std::isfinite(length)) {
      return fail(PlanarAreaError::DegenerateLoop, loop);
    }
    lengths.push_back(length);

    if (loop == 0) {
      outerArea = area;
      normalizedArea = area;
      continue;
    }
    for (size_t previous = 0; previous < loop; ++previous) {
      if (const auto crossing = IntersectingEdge(normalizedLoops[previous], normalized)) {
        return fail(PlanarAreaError::IntersectingLoops, loop, *crossing);
      }
    }
    if (!ContainsPoint(normalizedLoops.front(), normalized.front())) {
      return fail(PlanarAreaError::HoleOutside, loop, 0);
    }
    for (size_t previous = 1; previous < loop; ++previous) {
      if (ContainsPoint(normalizedLoops[previous], normalized.front()) ||
          ContainsPoint(normalized, normalizedLoops[previous].front())) {
        return fail(PlanarAreaError::NestedHoles, loop);
      }
    }
    normalizedArea -= area;
  }

  PlanarAreaResult result{
      .area = (normalizedArea * frame->extent) * frame->extent,
      .perimeter = std::accumulate(lengths.begin(), lengths.end(), 0.0),
      .coplanarityTolerance = coplanarityTolerance,
      .closureTolerance = closureTolerance,
      .loopLengths = std::move(lengths),
  };
  if (!std::isfinite(result.area) || result.area <= 0.0 || !std::isfinite(result.perimeter)) {
    return fail(PlanarAreaError::DegenerateLoop, 0);
  }
  if (!FillPlanarLoops(result, *frame, normalizedLoops, normalizedArea, outerArea)) {
    return fail(PlanarAreaError::TriangulationFailed, 0);
  }
  return result;
}

} // namespace container::renderer

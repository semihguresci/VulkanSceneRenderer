#include "Container/renderer/bim/MeasurementRegionSelection.h"

#include <glm/geometric.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <set>
#include <tuple>
#include <utility>

namespace container::renderer {
namespace {

constexpr double kPixelTolerance = 1e-9;
constexpr size_t kNoFace = std::numeric_limits<size_t>::max();

template <glm::length_t Size>
bool IsFinite(const glm::vec<Size, double> &point) {
  for (glm::length_t axis = 0; axis < Size; ++axis) {
    if (!std::isfinite(point[axis])) {
      return false;
    }
  }
  return true;
}

template <typename Point, typename Distance>
void ClipPolygon(std::vector<Point> &polygon, std::vector<Point> &scratch,
                 Distance distance) {
  if (polygon.empty()) {
    return;
  }
  scratch.clear();
  Point previous = polygon.back();
  double previousDistance = distance(previous);
  for (const Point &current : polygon) {
    const double currentDistance = distance(current);
    if (!std::isfinite(previousDistance) || !std::isfinite(currentDistance)) {
      polygon.clear();
      return;
    }
    const bool previousInside = previousDistance >= 0.0;
    const bool currentInside = currentDistance >= 0.0;
    if (previousInside != currentInside) {
      const double scale = std::max(std::abs(previousDistance), std::abs(currentDistance));
      const double d = previousDistance / scale;
      const double t = d / (d - currentDistance / scale);
      scratch.push_back(glm::mix(previous, current, t));
    }
    if (currentInside) {
      scratch.push_back(current);
    }
    previous = current;
    previousDistance = currentDistance;
  }
  polygon.swap(scratch);
}

struct ScreenBounds {
  glm::dvec2 min{std::numeric_limits<double>::infinity()};
  glm::dvec2 max{-std::numeric_limits<double>::infinity()};

  void extend(glm::dvec2 point) {
    for (glm::length_t axis = 0; axis < 2; ++axis) {
      min[axis] = std::min(min[axis], point[axis]);
      max[axis] = std::max(max[axis], point[axis]);
    }
  }

  bool overlaps(const ScreenBounds &other) const {
    return min.x <= other.max.x + kPixelTolerance && min.y <= other.max.y + kPixelTolerance &&
           max.x + kPixelTolerance >= other.min.x && max.y + kPixelTolerance >= other.min.y;
  }
};

template <typename Point>
ScreenBounds BoundsOf(std::span<const Point> polygon) {
  ScreenBounds bounds;
  for (const Point &point : polygon) {
    bounds.extend(glm::dvec2(point));
  }
  return bounds;
}

double Turn(glm::dvec2 a, glm::dvec2 b, glm::dvec2 c) {
  const glm::dvec2 along = b - a;
  const glm::dvec2 toward = c - a;
  return along.x * toward.y - along.y * toward.x;
}

int Orientation(glm::dvec2 a, glm::dvec2 b, glm::dvec2 c) {
  const double tolerance = kPixelTolerance * std::max(std::abs(b.x - a.x), std::abs(b.y - a.y));
  const double cross = Turn(a, b, c);
  if (cross > tolerance) {
    return 1;
  }
  return cross < -tolerance ? -1 : 0;
}

bool WithinEdgeBounds(glm::dvec2 point, glm::dvec2 a, glm::dvec2 b) {
  return point.x >= std::min(a.x, b.x) - kPixelTolerance &&
         point.x <= std::max(a.x, b.x) + kPixelTolerance &&
         point.y >= std::min(a.y, b.y) - kPixelTolerance &&
         point.y <= std::max(a.y, b.y) + kPixelTolerance;
}

bool EdgesIntersect(glm::dvec2 a, glm::dvec2 b, glm::dvec2 c, glm::dvec2 d) {
  const int abC = Orientation(a, b, c);
  const int abD = Orientation(a, b, d);
  const int cdA = Orientation(c, d, a);
  const int cdB = Orientation(c, d, b);
  return (abC * abD < 0 && cdA * cdB < 0) ||
      (abC == 0 && WithinEdgeBounds(c, a, b)) || (abD == 0 && WithinEdgeBounds(d, a, b)) ||
      (cdA == 0 && WithinEdgeBounds(a, c, d)) || (cdB == 0 && WithinEdgeBounds(b, c, d));
}

template <typename Point>
bool ContainsScreenPoint(std::span<const Point> polygon, glm::dvec2 point) {
  bool inside = false;
  glm::dvec2 a(polygon.back());
  for (const Point &next : polygon) {
    const glm::dvec2 b(next);
    if (Orientation(a, b, point) == 0 && WithinEdgeBounds(point, a, b)) {
      return true;
    }
    if ((a.y > point.y) != (b.y > point.y)) {
      const double x = std::lerp(a.x, b.x, (point.y - a.y) / (b.y - a.y));
      if (point.x < x) {
        inside = !inside;
      }
    }
    a = b;
  }
  return inside;
}

bool PolygonsOverlap(std::span<const glm::dvec3> surface,
                     std::span<const glm::dvec2> region) {
  for (const glm::dvec3 &vertex : surface) {
    if (ContainsScreenPoint(region, glm::dvec2(vertex))) {
      return true;
    }
  }
  glm::dvec2 previous = region.back();
  for (const glm::dvec2 &point : region) {
    if (ContainsScreenPoint(surface, point)) {
      return true;
    }
    glm::dvec2 priorVertex(surface.back());
    for (const glm::dvec3 &vertex : surface) {
      const glm::dvec2 nextVertex(vertex);
      if (EdgesIntersect(previous, point, priorVertex, nextVertex)) {
        return true;
      }
      priorVertex = nextVertex;
    }
    previous = point;
  }
  return false;
}

struct ScreenClipScratch {
  std::vector<glm::dvec4> world;
  std::vector<glm::dvec4> outside;
  std::vector<glm::dvec4> clip;
  std::vector<glm::dvec4> scratch;
  std::vector<glm::dvec3> screen;
};

template <typename Visit>
bool VisitScreenPolygons(const MeasurementRegionFace &face,
                         const glm::dmat4 &viewProjection, glm::ivec2 extent,
                         std::span<const glm::dvec4> keepPlanes,
                         std::span<const glm::dvec4> excludedBoxPlanes,
                         ScreenClipScratch &buffers, Visit visit) {
  constexpr std::array frustum{
      glm::dvec4(1, 0, 0, 1), glm::dvec4(-1, 0, 0, 1),
      glm::dvec4(0, 1, 0, 1), glm::dvec4(0, -1, 0, 1),
      glm::dvec4(0, 0, 1, 0), glm::dvec4(0, 0, -1, 1),
  };
  const auto visitProjected = [&](std::span<const glm::dvec4> polygon) {
    buffers.clip.clear();
    for (const glm::dvec4 &vertex : polygon) {
      const glm::dvec4 clip = viewProjection * vertex;
      if (!IsFinite(clip)) {
        return false;
      }
      buffers.clip.push_back(clip);
    }
    for (const glm::dvec4 &plane : frustum) {
      ClipPolygon(buffers.clip, buffers.scratch, [&](const glm::dvec4 &vertex) {
        return glm::dot(plane, vertex);
      });
    }
    if (buffers.clip.empty()) {
      return false;
    }
    buffers.screen.clear();
    for (const glm::dvec4 &clip : buffers.clip) {
      if (clip.w <= 0.0) {
        return false;
      }
      const glm::dvec3 ndc = glm::dvec3(clip) / clip.w;
      // Match the scene's negative-height viewport and Vulkan reverse-Z.
      buffers.screen.emplace_back((0.5 + ndc.x * 0.5) * extent.x,
                                  (0.5 - ndc.y * 0.5) * extent.y, ndc.z);
    }
    return visit(std::span<const glm::dvec3>{buffers.screen});
  };

  buffers.world.clear();
  for (const glm::dvec3 &point : face.worldPositions) {
    if (!IsFinite(point)) {
      return false;
    }
    buffers.world.emplace_back(point, 1.0);
  }
  for (const glm::dvec4 &plane : keepPlanes) {
    ClipPolygon(buffers.world, buffers.scratch, [&](const glm::dvec4 &vertex) {
      return glm::dot(plane, vertex);
    });
  }
  if (excludedBoxPlanes.empty()) {
    return visitProjected(buffers.world);
  }

  // Subtract the convex box by emitting each outside piece and continuing
  // clipping only the still-inside remainder. Coplanar excluded faces stay
  // excluded unless part of the face strictly extends outside the box.
  for (const glm::dvec4 &plane : excludedBoxPlanes) {
    const auto distance = [&](const glm::dvec4 &vertex) { return glm::dot(plane, vertex); };
    if (std::ranges::any_of(buffers.world, [&](const glm::dvec4 &vertex) {
          return distance(vertex) < 0.0;
        })) {
      buffers.outside = buffers.world;
      ClipPolygon(buffers.outside, buffers.scratch, [&](const glm::dvec4 &vertex) {
        return -distance(vertex);
      });
      if (visitProjected(buffers.outside)) {
        return true;
      }
    }
    ClipPolygon(buffers.world, buffers.scratch, distance);
  }
  return false;
}

struct PixelBounds {
  glm::ivec2 first{0};
  glm::ivec2 end{0};

  bool empty() const { return first.x >= end.x || first.y >= end.y; }
};

PixelBounds PixelsWithin(const ScreenBounds &bounds, const PixelBounds &limit) {
  PixelBounds result;
  for (glm::length_t axis = 0; axis < 2; ++axis) {
    const double first = std::ceil(bounds.min[axis] - 0.5 - kPixelTolerance);
    const double end = std::floor(bounds.max[axis] - 0.5 + kPixelTolerance) + 1.0;
    const double lo = limit.first[axis];
    const double hi = limit.end[axis];
    result.first[axis] = static_cast<int>(std::clamp(first, lo, hi));
    result.end[axis] = static_cast<int>(std::clamp(end, lo, hi));
  }
  return result;
}

struct RegionRaster {
  struct Sample {
    double depth{0.0};
    size_t face{kNoFace};
  };

  explicit RegionRaster(PixelBounds bounds, std::span<const glm::dvec2> polygon)
      : bounds(bounds), width(static_cast<size_t>(bounds.end.x - bounds.first.x)),
        inside(width * static_cast<size_t>(bounds.end.y - bounds.first.y)),
        winners(inside.size()) {
    std::vector<double> crossings;
    crossings.reserve(polygon.size());
    for (int y = bounds.first.y; y < bounds.end.y; ++y) {
      const double row = y + 0.5;
      crossings.clear();
      glm::dvec2 a = polygon.back();
      for (const glm::dvec2 b : polygon) {
        if (a.y == b.y) {
          if (std::abs(row - a.y) <= kPixelTolerance) {
            markRange(y, std::min(a.x, b.x), std::max(a.x, b.x));
          }
        } else if (row >= std::min(a.y, b.y) && row <= std::max(a.y, b.y)) {
          const double x = std::lerp(a.x, b.x, (row - a.y) / (b.y - a.y));
          markRange(y, x, x);
          if ((a.y > row) != (b.y > row)) {
            crossings.push_back(x);
          }
        }
        a = b;
      }
      std::ranges::sort(crossings);
      for (size_t i = 1; i < crossings.size(); i += 2) {
        markRange(y, crossings[i - 1], crossings[i]);
      }
    }
  }

  size_t index(int x, int y) const {
    return static_cast<size_t>(y - bounds.first.y) * width +
           static_cast<size_t>(x - bounds.first.x);
  }

  void markRange(int y, double left, double right) {
    const int first = static_cast<int>(std::clamp(std::ceil(left - 0.5 - kPixelTolerance),
        static_cast<double>(bounds.first.x), static_cast<double>(bounds.end.x)));
    const int end = static_cast<int>(std::clamp(std::floor(right - 0.5 + kPixelTolerance) + 1.0,
        static_cast<double>(bounds.first.x), static_cast<double>(bounds.end.x)));
    for (int x = first; x < end; ++x) {
      inside[index(x, y)] = true;
    }
  }

  PixelBounds bounds;
  size_t width;
  std::vector<bool> inside;
  std::vector<Sample> winners;
};

bool TopLeftEdge(glm::dvec2 a, glm::dvec2 b) {
  return (b.y < a.y) || (b.y == a.y && b.x > a.x);
}

bool InTriangleHalfPlane(double value, bool inclusive) {
  return value > 0.0 || (value == 0.0 && inclusive);
}

void Rasterize(RegionRaster &raster, std::span<const glm::dvec3> polygon,
               std::span<const MeasurementRegionFace> faces, size_t index) {
  const auto &face = faces[index];
  for (size_t vertex = 2; vertex < polygon.size(); ++vertex) {
    std::array corners{polygon.front(), polygon[vertex - 1], polygon[vertex]};
    double area = Turn(glm::dvec2(corners[0]), glm::dvec2(corners[1]), glm::dvec2(corners[2]));
    // Authored CCW becomes negative signed area in the top-left framebuffer.
    if (area == 0.0 || (area > 0.0 && face.cullMode == MeasurementTriangleCullMode::Back) ||
        (area < 0.0 && face.cullMode == MeasurementTriangleCullMode::Front)) {
      continue;
    }
    if (area < 0.0) {
      std::swap(corners[1], corners[2]);
      area = -area;
    }
    const glm::dvec2 a(corners[0]);
    const glm::dvec2 b(corners[1]);
    const glm::dvec2 c(corners[2]);
    const std::array topLeft{TopLeftEdge(b, c), TopLeftEdge(c, a), TopLeftEdge(a, b)};
    const auto pixels = PixelsWithin(BoundsOf(std::span<const glm::dvec3>{corners}), raster.bounds);
    for (int y = pixels.first.y; y < pixels.end.y; ++y) {
      for (int x = pixels.first.x; x < pixels.end.x; ++x) {
        const size_t sample = raster.index(x, y);
        if (!raster.inside[sample]) {
          continue;
        }
        const glm::dvec2 point(x + 0.5, y + 0.5);
        const double weightA = Turn(b, c, point);
        const double weightB = Turn(c, a, point);
        const double weightC = Turn(a, b, point);
        if (!InTriangleHalfPlane(weightA, topLeft[0]) ||
            !InTriangleHalfPlane(weightB, topLeft[1]) ||
            !InTriangleHalfPlane(weightC, topLeft[2])) {
          continue;
        }
        const double depth = (weightA * corners[0].z + weightB * corners[1].z +
                              weightC * corners[2].z) / area;
        auto &winner = raster.winners[sample];
        // Reverse-Z selects larger depth. Resolve true ties by occurrence/ID
        // so a change in submission order does not change the selection.
        if (winner.face == kNoFace || depth > winner.depth ||
            (depth == winner.depth && std::tie(face.occurrence, face.id, face.selectable) <
             std::tie(faces[winner.face].occurrence, faces[winner.face].id, faces[winner.face].selectable))) {
          winner = {depth, index};
        }
      }
    }
  }
}

MeasurementRegionHits FinishHits(std::span<const MeasurementRegionFace> faces,
                                 MeasurementRegionHits hits, MeasurementRegionTarget target) {
  if (target == MeasurementRegionTarget::Occurrences) {
    for (auto &[occurrence, ids] : hits) {
      ids.clear();
    }
    for (const auto &face : faces) {
      if (const auto found = hits.find(face.occurrence); found != hits.end()) {
        found->second.push_back(face.id);
      }
    }
  }
  for (auto &[occurrence, ids] : hits) {
    std::ranges::sort(ids);
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  }
  return hits;
}

} // namespace

MeasurementRegionHits SelectMeasurementScreenRegion(
    std::span<const MeasurementRegionFace> faces, std::span<const glm::dvec2> polygon,
    const glm::dmat4 &viewProjection, glm::ivec2 framebufferExtent,
    MeasurementRegionTarget target, MeasurementRegionVisibility visibility,
    std::span<const glm::dvec4> keepPlanes,
    std::span<const glm::dvec4> excludedBoxPlanes) {
  MeasurementRegionHits hits;
  if (faces.empty() || polygon.size() < 3 || framebufferExtent.x <= 0 || framebufferExtent.y <= 0 ||
      !std::ranges::all_of(polygon, [](const glm::dvec2 &point) { return IsFinite(point); })) {
    return hits;
  }
  const auto second = std::ranges::find_if(polygon, [&](glm::dvec2 point) {
    return point != polygon.front();
  });
  if (second == polygon.end() || !std::ranges::any_of(polygon, [&](glm::dvec2 point) {
        return Orientation(polygon.front(), *second, point) != 0;
      })) {
    return hits;
  }

  const ScreenBounds bounds = BoundsOf(polygon);
  const PixelBounds pixels = PixelsWithin(bounds, {{0, 0}, framebufferExtent});
  ScreenClipScratch clip;
  if (visibility == MeasurementRegionVisibility::Through) {
    for (const auto &face : faces) {
      if (face.displayed && face.selectable && VisitScreenPolygons(face, viewProjection,
              framebufferExtent, keepPlanes, excludedBoxPlanes, clip,
              [&](std::span<const glm::dvec3> surface) {
                return bounds.overlaps(BoundsOf(surface)) && PolygonsOverlap(surface, polygon);
              })) {
        hits[face.occurrence].push_back(face.id);
      }
    }
  } else if (!pixels.empty()) {
    RegionRaster raster(pixels, polygon);
    for (size_t index = 0; index < faces.size(); ++index) {
      const auto &face = faces[index];
      if (face.displayed) {
        VisitScreenPolygons(face, viewProjection, framebufferExtent, keepPlanes,
                            excludedBoxPlanes, clip, [&](std::span<const glm::dvec3> surface) {
          if (bounds.overlaps(BoundsOf(surface))) {
            Rasterize(raster, surface, faces, index);
          }
          return false;
        });
      }
    }
    std::vector<bool> included(faces.size());
    for (const auto &sample : raster.winners) {
      if (sample.face != kNoFace && !included[sample.face] && faces[sample.face].selectable) {
        included[sample.face] = true;
        const auto &face = faces[sample.face];
        hits[face.occurrence].push_back(face.id);
      }
    }
  }
  return FinishHits(faces, std::move(hits), target);
}

std::optional<glm::dmat3> MeasurementRegionBoxAxes(const MeasurementRegionBox &box) {
  if (!IsFinite(box.center) || !IsFinite(box.rotationDegrees) || !IsFinite(box.dimensions) ||
      box.dimensions.x <= 0.0 || box.dimensions.y <= 0.0 || box.dimensions.z <= 0.0) {
    return std::nullopt;
  }
  glm::dvec3 sine;
  glm::dvec3 cosine;
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    const double angle = std::remainder(box.rotationDegrees[axis], 360.0) *
                         (std::numbers::pi / 180.0);
    sine[axis] = std::sin(angle);
    cosine[axis] = std::cos(angle);
  }
  const glm::dmat3 rx(1.0, 0.0, 0.0, 0.0, cosine.x, sine.x, 0.0, -sine.x, cosine.x);
  const glm::dmat3 ry(cosine.y, 0.0, -sine.y, 0.0, 1.0, 0.0, sine.y, 0.0, cosine.y);
  const glm::dmat3 rz(cosine.z, sine.z, 0.0, -sine.z, cosine.z, 0.0, 0.0, 0.0, 1.0);
  return rz * ry * rx;
}

MeasurementRegionHits SelectMeasurementBox(std::span<const MeasurementRegionFace> faces,
                                            const MeasurementRegionBox &box,
                                            MeasurementRegionTarget target,
                                            MeasurementRegionBoxRule rule) {
  MeasurementRegionHits hits;
  const auto axes = MeasurementRegionBoxAxes(box);
  if (!axes) {
    return hits;
  }
  const bool fullyContained = rule == MeasurementRegionBoxRule::Contained;
  const glm::dvec3 half = box.dimensions * 0.5;
  const glm::dmat3 localFromWorld = glm::transpose(*axes);
  std::set<MeasurementSurfaceSelection::Occurrence> outside;
  std::vector<glm::dvec3> triangle;
  std::vector<glm::dvec3> scratch;
  for (const auto &face : faces) {
    triangle.clear();
    for (const glm::dvec3 &point : face.worldPositions) {
      triangle.push_back(localFromWorld * (point - box.center));
    }
    const bool valid = std::ranges::all_of(triangle, [](const glm::dvec3 &point) {
      return IsFinite(point);
    });
    glm::dvec3 paddedHalf = half;
    bool contained = false;
    if (valid) {
      // Allow only representation roundoff at an inclusive boundary, scaled
      // by the magnitude of each local coordinate and the box on that axis.
      constexpr double roundoff = 32.0 * std::numeric_limits<double>::epsilon();
      for (glm::length_t axis = 0; axis < 3; ++axis) {
        const double scale = std::max({half[axis], std::abs(triangle[0][axis]),
            std::abs(triangle[1][axis]), std::abs(triangle[2][axis])});
        paddedHalf[axis] += roundoff * scale;
      }
      contained = std::ranges::all_of(triangle, [&](const glm::dvec3 &p) {
        return std::abs(p.x) <= paddedHalf.x && std::abs(p.y) <= paddedHalf.y &&
               std::abs(p.z) <= paddedHalf.z;
      });
    }
    if (fullyContained && target == MeasurementRegionTarget::Occurrences && !contained) {
      outside.insert(face.occurrence);
    }
    if (!valid || !face.selectable) {
      continue;
    }
    if (contained) {
      hits[face.occurrence].push_back(face.id);
    } else if (!fullyContained) {
      for (glm::length_t axis = 0; axis < 3; ++axis) {
        ClipPolygon(triangle, scratch, [&](const glm::dvec3 &p) { return paddedHalf[axis] + p[axis]; });
        ClipPolygon(triangle, scratch, [&](const glm::dvec3 &p) { return paddedHalf[axis] - p[axis]; });
      }
      if (!triangle.empty()) {
        hits[face.occurrence].push_back(face.id);
      }
    }
  }
  for (const auto &occurrence : outside) {
    hits.erase(occurrence);
  }
  return FinishHits(faces, std::move(hits), target);
}

} // namespace container::renderer

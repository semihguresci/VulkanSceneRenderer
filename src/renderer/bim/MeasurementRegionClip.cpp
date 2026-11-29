#include "Container/renderer/bim/MeasurementRegionClip.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/matrix.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace container::renderer {
namespace {

using Triangle = std::array<glm::dvec3, 3>;
constexpr double kBoundaryRelativeTolerance = 64.0 * std::numeric_limits<double>::epsilon();

bool IsFinite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

void AppendDistinct(std::vector<glm::dvec3> &polygon, glm::dvec3 point) {
  if (polygon.empty() || polygon.back() != point) polygon.push_back(point);
}

glm::dvec3 EdgePlaneIntersection(glm::dvec3 first, glm::dvec3 second,
                                 glm::length_t axis, double boundary) {
  // Scale the two same-unit distances before subtracting them. The two
  // endpoints lie on opposite sides, so their unscaled difference may overflow.
  double start = first[axis] - boundary;
  double end = second[axis] - boundary;
  if (!std::isfinite(start) || !std::isfinite(end)) {
    start = first[axis] * 0.5 - boundary * 0.5;
    end = second[axis] * 0.5 - boundary * 0.5;
  }
  const double scale = std::max(std::abs(start), std::abs(end));
  const double t = (start / scale) / ((start / scale) - (end / scale));
  glm::dvec3 point;
  for (glm::length_t i = 0; i < 3; ++i) point[i] = std::lerp(first[i], second[i], t);
  point[axis] = boundary;
  return point;
}

void ClipHalfSpace(std::vector<glm::dvec3> &polygon, std::vector<glm::dvec3> &scratch,
                   glm::length_t axis, double boundary, bool upper) {
  if (polygon.empty()) return;
  const auto inside = [axis, boundary, upper](glm::dvec3 point) {
    return upper ? point[axis] <= boundary : point[axis] >= boundary;
  };
  scratch.clear();
  glm::dvec3 previous = polygon.back();
  bool previousInside = inside(previous);
  for (const auto current : polygon) {
    const bool currentInside = inside(current);
    if (currentInside != previousInside)
      AppendDistinct(scratch, EdgePlaneIntersection(previous, current, axis, boundary));
    if (currentInside) AppendDistinct(scratch, current);
    previous = current;
    previousInside = currentInside;
  }
  if (scratch.size() > 1 && scratch.front() == scratch.back()) scratch.pop_back();
  polygon.swap(scratch);
}

double Length(glm::dvec3 value) {
  return std::hypot(value.x, value.y, value.z);
}

double TriangleArea(const Triangle &triangle) {
  const glm::dvec3 a = triangle[1] - triangle[0];
  const glm::dvec3 b = triangle[2] - triangle[0];
  const double aLength = Length(a), bLength = Length(b);
  if (aLength == 0 || bLength == 0) return 0.0;
  if (!std::isfinite(aLength) || !std::isfinite(bLength)) return std::numeric_limits<double>::infinity();
  const double cross = Length(glm::cross(a / aLength, b / bLength));
  int aExponent, bExponent, crossExponent;
  const double aFraction = std::frexp(aLength, &aExponent);
  const double bFraction = std::frexp(bLength, &bExponent);
  const double crossFraction = std::frexp(cross, &crossExponent);
  return std::ldexp(aFraction * bFraction * crossFraction * 0.5, aExponent + bExponent + crossExponent);
}

}  // namespace

glm::dvec3 MeasurementRegionClipFrame::toLocal(glm::dvec3 world) const {
  return glm::transpose(axes) * (world - center);
}

glm::dvec3 MeasurementRegionClipFrame::toWorld(glm::dvec3 local) const {
  return center + axes * local;
}

glm::dvec3 MeasurementRegionClipFrame::snapLocalToBoundary(glm::dvec3 local) const {
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    if (std::abs(std::abs(local[axis]) - halfExtents[axis]) <= boundaryTolerance[axis])
      local[axis] = std::copysign(halfExtents[axis], local[axis]);
  }
  return local;
}

std::optional<MeasurementRegionClipFrame> MakeMeasurementRegionClipFrame(const MeasurementRegionBox &box) {
  const auto axes = MeasurementRegionBoxAxes(box);
  if (!axes) return std::nullopt;
  const glm::dvec3 half = box.dimensions * 0.5;
  const glm::dvec3 worldRadius = glm::abs((*axes)[0]) * half.x + glm::abs((*axes)[1]) * half.y +
                                glm::abs((*axes)[2]) * half.z;
  if (!IsFinite(box.center + worldRadius) || !IsFinite(box.center - worldRadius)) return std::nullopt;
  for (glm::length_t axis = 0; axis < 3; ++axis) {
    const auto offset = (*axes)[axis] * half[axis];
    if (half[axis] <= 0.0 || box.center + offset == box.center - offset) return std::nullopt;
  }
  return MeasurementRegionClipFrame{box.center, *axes, half, half * kBoundaryRelativeTolerance};
}

MeasurementRegionSurfaceClip ClipMeasurementRegionSurface(std::span<const Triangle> worldTriangles,
                                                         const MeasurementRegionClipFrame &frame,
                                                         size_t previewLimit) {
  MeasurementRegionSurfaceClip report;
  std::vector<glm::dvec3> polygon, scratch;
  polygon.reserve(9);
  scratch.reserve(9);
  std::vector<Triangle> previewParts;
  previewParts.reserve(7);
  double rounding = 0.0;

  for (const auto &source : worldTriangles) {
    polygon.clear();
    for (const auto point : source) polygon.push_back(frame.snapLocalToBoundary(frame.toLocal(point)));
    if (!std::ranges::all_of(polygon, IsFinite)) {
      ++report.invalidFaceCount;
      continue;
    }
    const bool contained = std::ranges::all_of(polygon, [&](glm::dvec3 p) {
      return std::abs(p.x) <= frame.halfExtents.x && std::abs(p.y) <= frame.halfExtents.y &&
             std::abs(p.z) <= frame.halfExtents.z;
    });
    if (!contained) {
      for (glm::length_t axis = 0; axis < 3 && polygon.size() >= 3; ++axis) {
        ClipHalfSpace(polygon, scratch, axis, -frame.halfExtents[axis], false);
        ClipHalfSpace(polygon, scratch, axis, frame.halfExtents[axis], true);
      }
    }
    previewParts.clear();
    size_t positiveParts = 0;
    double area = 0.0;
    for (size_t i = 2; i < polygon.size(); ++i) {
      const Triangle piece{polygon.front(), polygon[i - 1], polygon[i]};
      const double pieceArea = TriangleArea(piece);
      if (pieceArea == 0.0) continue;
      area += pieceArea;
      ++positiveParts;
      if (previewParts.size() < previewLimit - report.previewTriangles.size()) previewParts.push_back(piece);
    }
    if (!std::isfinite(area)) {
      ++report.invalidFaceCount;
      continue;
    }
    if (area == 0.0) continue;
    ++report.clippedFaceCount;
    if (std::isfinite(report.area)) {
      const double adjusted = area - rounding;
      const double next = report.area + adjusted;
      rounding = std::isfinite(next) ? (next - report.area) - adjusted : 0.0;
      report.area = next;
    }
    report.previewTruncated |= previewParts.size() < positiveParts;
    for (auto &piece : previewParts) {
      for (auto &point : piece) point = frame.toWorld(point);
      report.previewTriangles.push_back(piece);
    }
  }
  return report;
}

}  // namespace container::renderer

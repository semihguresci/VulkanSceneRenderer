#include "Container/renderer/bim/ViewportMeasurementCircle.h"

#include <glm/geometric.hpp>
#include <glm/mat3x3.hpp>
#include <glm/matrix.hpp>
#include <glm/vec2.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>
#include <tuple>
#include <vector>

namespace container::renderer {
namespace {

constexpr double kMinimumSpreadRatio = 1e-8;
constexpr double kRadialToleranceRatio = 0.01;
constexpr double kPlaneToleranceRatio = 0.005;
constexpr double kFullTurn = 2.0 * std::numbers::pi;
constexpr double kDegreesPerRadian = 180.0 / std::numbers::pi;
constexpr double kAngularRoundoff = 1e-8;

bool IsFinite(glm::dvec3 point) {
  return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z);
}

struct CircleFrame {
  glm::dvec3 origin;
  double extent;
  glm::dvec3 centroid;
  glm::dvec3 u, v, axis;

  [[nodiscard]] glm::dvec3 normalized(glm::dvec3 point) const {
    return (point - origin) / extent - centroid;
  }

  [[nodiscard]] glm::dvec2 planar(glm::dvec3 point) const {
    return {glm::dot(point, u), glm::dot(point, v)};
  }
};

std::optional<CircleFrame> MakeCircleFrame(std::span<const glm::dvec3> points) {
  const glm::dvec3 origin = points.front();
  double extent = 0.0;
  for (const auto point : points) {
    const auto delta = point - origin;
    extent = std::max({extent, std::abs(delta.x), std::abs(delta.y), std::abs(delta.z)});
  }
  if (!(extent > 0.0) || !std::isfinite(extent)) return std::nullopt;

  glm::dvec3 centroid(0.0);
  for (const auto point : points) centroid += (point - origin) / extent;
  centroid /= static_cast<double>(points.size());

  glm::dmat3 covariance(0.0);
  for (const auto point : points) {
    const auto delta = (point - origin) / extent - centroid;
    covariance += glm::outerProduct(delta, delta);
  }

  // The least-variance eigenvector is the orthogonal least-squares plane
  // normal. In this normalized 3x3 symmetric problem Jacobi rotations avoid
  // needing an approximate initial normal or privileging any world plane.
  constexpr std::array pairs{std::array{0, 1}, std::array{0, 2}, std::array{1, 2}};
  constexpr double epsilon = 16.0 * std::numeric_limits<double>::epsilon();
  glm::dmat3 eigenvectors(1.0);
  for (int sweep = 0; sweep < 16; ++sweep) {
    bool rotated = false;
    for (const auto [a, b] : pairs) {
      const double offDiagonal = covariance[b][a];
      if (std::abs(offDiagonal) <= epsilon * std::max(covariance[a][a], covariance[b][b]))
        continue;
      const double delta = (covariance[b][b] - covariance[a][a]) * 0.5;
      const double tangent = offDiagonal / (delta + std::copysign(std::hypot(delta, offDiagonal), delta));
      const double cosine = 1.0 / std::hypot(1.0, tangent);
      const double sine = cosine * tangent;
      glm::dmat3 rotation(1.0);
      rotation[a][a] = rotation[b][b] = cosine;
      rotation[a][b] = -sine;
      rotation[b][a] = sine;
      covariance = glm::transpose(rotation) * covariance * rotation;
      eigenvectors *= rotation;
      rotated = true;
    }
    if (!rotated) break;
  }

  std::array indices{0, 1, 2};
  std::ranges::stable_sort(indices, {}, [&](int index) { return covariance[index][index]; });
  if (!(covariance[indices[1]][indices[1]] > kMinimumSpreadRatio * covariance[indices[2]][indices[2]]))
    return std::nullopt;

  glm::dvec3 axis = glm::normalize(eigenvectors[indices[0]]);
  const glm::dvec3 u = glm::normalize(eigenvectors[indices[2]]);
  glm::length_t dominant = 0;
  for (glm::length_t i = 1; i < 3; ++i) {
    if (std::abs(axis[i]) > std::abs(axis[dominant]) + epsilon) dominant = i;
  }
  if (axis[dominant] < 0.0) axis = -axis;
  return CircleFrame{origin, extent, centroid, u, glm::cross(axis, u), axis};
}

std::optional<glm::dvec2> AlgebraicCenter(std::span<const glm::dvec2> points) {
  // With the samples centered, fit |p|² = 2*c·p + constant. Eliminating
  // the intercept gives this 2x2 system. Radius is then set independently
  // to the mean radial distance for the fitted center.
  double xx = 0.0, xy = 0.0, yy = 0.0;
  glm::dvec2 rhs(0.0);
  for (const auto point : points) {
    xx += point.x * point.x;
    xy += point.x * point.y;
    yy += point.y * point.y;
    rhs += 0.5 * glm::dot(point, point) * point;
  }
  const double determinant = xx * yy - xy * xy;
  if (!(determinant > 0.0)) return std::nullopt;
  return glm::dvec2(yy * rhs.x - xy * rhs.y, xx * rhs.y - xy * rhs.x) / determinant;
}

double Angle(glm::dvec2 point) { return std::atan2(point.y, point.x); }

double AngularCoverage(std::span<double> sortedAngles) {
  std::ranges::sort(sortedAngles);
  double largestGap = sortedAngles.front() + kFullTurn - sortedAngles.back();
  for (size_t i = 1; i < sortedAngles.size(); ++i)
    largestGap = std::max(largestGap, sortedAngles[i] - sortedAngles[i - 1]);
  return (kFullTurn - largestGap) * kDegreesPerRadian;
}

bool FollowsCircularOrder(std::span<const glm::dvec3> boundary,
                          const CircleFrame &frame, glm::dvec2 center) {
  // Reject backtracking and multi-turn/star polygons whose vertex samples
  // happen to lie on a circle. Either winding must make one complete turn.
  const auto angle = [&](glm::dvec3 point) { return Angle(frame.planar(frame.normalized(point)) - center); };
  double previous = angle(boundary.back());
  double total = 0.0, absoluteTotal = 0.0;
  for (const auto point : boundary) {
    const double current = angle(point);
    const double step = std::remainder(current - previous, kFullTurn);
    total += step;
    absoluteTotal += std::abs(step);
    previous = current;
  }
  return std::abs(std::abs(total) - kFullTurn) <= kAngularRoundoff &&
         absoluteTotal <= kFullTurn + kAngularRoundoff;
}

} // namespace

ViewportMeasurementCircle FitViewportMeasurementCircle(
    std::span<const glm::dvec3> worldPoints, MeasurementCircleInput input) {
  ViewportMeasurementCircle result;
  if (!std::ranges::all_of(worldPoints, IsFinite)) {
    result.status = MeasurementCircleStatus::NonFinitePoint;
    return result;
  }
  const bool boundary = input == MeasurementCircleInput::ClosedBoundary;
  if (boundary && worldPoints.size() > 1 && worldPoints.front() == worldPoints.back())
    worldPoints = worldPoints.first(worldPoints.size() - 1);

  // Sorting once both removes exact duplicate samples and gives stable
  // summation and plane orientation independent of pick order or winding.
  std::vector<glm::dvec3> points(worldPoints.begin(), worldPoints.end());
  std::ranges::sort(points, [](const glm::dvec3 &a, const glm::dvec3 &b) {
    return std::tie(a.x, a.y, a.z) < std::tie(b.x, b.y, b.z);
  });
  const auto duplicate = std::ranges::unique(points);
  points.erase(duplicate.begin(), duplicate.end());
  result.sampleCount = points.size();
  if (points.size() < (boundary ? 6u : 3u)) return result;
  result.status = MeasurementCircleStatus::Degenerate;
  if (boundary && points.size() != worldPoints.size()) return result;

  const auto frame = MakeCircleFrame(points);
  if (!frame) return result;
  std::vector<glm::dvec2> projected;
  projected.reserve(points.size());
  double planeMaximum = 0.0;
  for (const auto point : points) {
    const auto delta = frame->normalized(point);
    planeMaximum = std::max(planeMaximum, std::abs(glm::dot(delta, frame->axis)));
    projected.push_back(frame->planar(delta));
  }
  const auto center = AlgebraicCenter(projected);
  if (!center) return result;

  std::vector<double> angles;
  angles.reserve(points.size());
  const auto sampleCount = static_cast<double>(points.size());
  double radius = 0.0;
  for (auto &point : projected) {
    point -= *center;
    radius += std::hypot(point.x, point.y) / sampleCount;
    angles.push_back(Angle(point));
  }
  const double radiusWorld = radius * frame->extent;
  const glm::dvec3 centerWorld = frame->origin +
      (frame->centroid + center->x * frame->u + center->y * frame->v) * frame->extent;
  if (!(radiusWorld > 0.0) || !std::isfinite(radiusWorld) || !IsFinite(centerWorld)) return result;

  double radialSquares = 0.0;
  double radialMaximum = 0.0;
  for (const auto point : projected) {
    const double residual = std::abs(std::hypot(point.x, point.y) - radius);
    radialSquares += residual * residual / sampleCount;
    radialMaximum = std::max(radialMaximum, residual);
  }
  result.center = centerWorld;
  result.axis = frame->axis;
  result.radius = radiusWorld;
  result.radialRms = std::sqrt(radialSquares) * frame->extent;
  result.radialMaximum = radialMaximum * frame->extent;
  result.planarityMaximum = planeMaximum * frame->extent;
  result.radialTolerance = kRadialToleranceRatio * radiusWorld;
  result.planarityTolerance = kPlaneToleranceRatio * radiusWorld;
  result.coverageDegrees = AngularCoverage(angles);

  if (planeMaximum > kPlaneToleranceRatio * radius) {
    result.status = MeasurementCircleStatus::NonPlanar;
  } else if (result.coverageDegrees + kAngularRoundoff < (boundary ? 270.0 : 90.0)) {
    result.status = MeasurementCircleStatus::InsufficientArc;
  } else if (radialMaximum > kRadialToleranceRatio * radius ||
             (boundary && !FollowsCircularOrder(worldPoints, *frame, *center))) {
    result.status = MeasurementCircleStatus::NonCircular;
  } else {
    result.status = MeasurementCircleStatus::Valid;
  }
  return result;
}

const char *MeasurementCircleStatusText(MeasurementCircleStatus status) {
  switch (status) {
  case MeasurementCircleStatus::Valid: return "Circular fit within tolerance";
  case MeasurementCircleStatus::InsufficientPoints: return "More distinct rim samples required";
  case MeasurementCircleStatus::NonFinitePoint: return "Rim includes an invalid coordinate";
  case MeasurementCircleStatus::Degenerate: return "Rim samples are collinear or nearly degenerate";
  case MeasurementCircleStatus::NonPlanar: return "Rim exceeds the plane fit tolerance";
  case MeasurementCircleStatus::InsufficientArc: return "Rim samples cover too little of the circumference";
  case MeasurementCircleStatus::NonCircular: return "Rim does not fit a circular boundary";
  }
  return "Circular fit unavailable";
}

} // namespace container::renderer

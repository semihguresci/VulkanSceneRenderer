#pragma once

#include "Container/utility/SiteReferenceFrame.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <span>

namespace container::util::detail {

using SurveyRotation = std::array<SitePoint, 3>;
using HornMatrix4 = std::array<std::array<double, 4>, 4>;
inline constexpr double kSurveyCollinearityTolerance = 1e-8;

struct SurveyControlNormalization {
  SitePoint centroid{};
  double scale{};
  double transverseFraction{};
};

inline SitePoint SurveyDifference(const SitePoint& a, const SitePoint& b) {
  return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}

inline double SurveyLength(const SitePoint& point) {
  return std::hypot(point[0], point[1], point[2]);
}

inline SitePoint SurveyCross(const SitePoint& a, const SitePoint& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

// Normalize around a nearby midpoint before computing the centroid. The
// transverse fraction measures the controls' spread across the main baseline.
inline SurveyControlNormalization NormalizeSurveyControls(std::span<SitePoint> points) {
  auto minimum = points.front(), maximum = points.front();
  for (const auto& point : points) {
    for (size_t axis = 0; axis < point.size(); ++axis) {
      minimum[axis] = (std::min)(minimum[axis], point[axis]);
      maximum[axis] = (std::max)(maximum[axis], point[axis]);
    }
  }
  SitePoint anchor{};
  double scale = 0.0;
  for (size_t axis = 0; axis < anchor.size(); ++axis) {
    anchor[axis] = std::midpoint(minimum[axis], maximum[axis]);
    scale = (std::max)({scale, std::abs(maximum[axis] - anchor[axis]), std::abs(minimum[axis] - anchor[axis])});
  }
  if (scale == 0.0) return {};

  SitePoint mean{};
  for (auto& point : points) {
    for (size_t axis = 0; axis < point.size(); ++axis) {
      point[axis] = (point[axis] - anchor[axis]) / scale;
      mean[axis] += point[axis] / static_cast<double>(points.size());
    }
  }
  for (auto& point : points) point = SurveyDifference(point, mean);
  const auto farthest = std::ranges::max_element(points, {}, SurveyLength);
  const double span = SurveyLength(*farthest);
  double transverse = 0.0;
  for (const auto& point : points)
    transverse = (std::max)(transverse, SurveyLength(SurveyCross(*farthest, point)));

  SitePoint centroid{};
  for (size_t axis = 0; axis < centroid.size(); ++axis)
    centroid[axis] = std::fma(scale, mean[axis], anchor[axis]);
  return {centroid, scale, transverse / (span * span)};
}

// Horn (1987), closed-form absolute orientation from unit quaternions.
// https://people.csail.mit.edu/bkph/papers/Absolute_Orientation.pdf
inline HornMatrix4 SurveyHornMatrix(std::span<const SitePoint> source, std::span<const SitePoint> target) {
  SurveyRotation covariance{};
  for (size_t index = 0; index < source.size(); ++index)
    for (size_t row = 0; row < 3; ++row)
      for (size_t col = 0; col < 3; ++col)
        covariance[row][col] = std::fma(source[index][row], target[index][col], covariance[row][col]);

  const auto& [xx, xy, xz] = covariance[0];
  const auto& [yx, yy, yz] = covariance[1];
  const auto& [zx, zy, zz] = covariance[2];
  return {{{xx + yy + zz, yz - zy, zx - xz, xy - yx},
           {yz - zy, xx - yy - zz, xy + yx, zx + xz},
           {zx - xz, xy + yx, -xx + yy - zz, yz + zy},
           {xy - yx, zx + xz, yz + zy, -xx - yy + zz}}};
}

inline std::optional<SurveyRotation> SolveSurveyRotation(std::span<const SitePoint> source,
                                                         std::span<const SitePoint> target) {
  auto matrix = SurveyHornMatrix(source, target);
  HornMatrix4 vectors{};
  double magnitude = 0.0;
  for (size_t i = 0; i < vectors.size(); ++i) {
    vectors[i][i] = 1.0;
    for (double value : matrix[i]) magnitude = (std::max)(magnitude, std::abs(value));
  }
  const double roundoff = magnitude * std::numeric_limits<double>::epsilon();

  // Symmetric Jacobi sweeps also converge when the optimal rotation is 180°
  // and its quaternion is orthogonal to the identity quaternion.
  for (size_t sweep = 0; sweep < 32; ++sweep) {
    bool changed = false;
    for (size_t p = 0; p < matrix.size(); ++p) {
      for (size_t q = p + 1; q < matrix.size(); ++q) {
        const double off = matrix[p][q];
        if (std::abs(off) <= roundoff * 8.0) continue;
        changed = true;
        const double tau = (matrix[q][q] - matrix[p][p]) / (2.0 * off);
        const double tangent = std::copysign(1.0 / (std::abs(tau) + std::hypot(1.0, tau)), tau);
        const double cosine = 1.0 / std::sqrt(1.0 + tangent * tangent);
        const double sine = tangent * cosine;
        matrix[p][p] -= tangent * off;
        matrix[q][q] += tangent * off;
        matrix[p][q] = matrix[q][p] = 0.0;
        for (size_t k = 0; k < matrix.size(); ++k) {
          if (k != p && k != q) {
            const double kp = matrix[k][p], kq = matrix[k][q];
            matrix[k][p] = matrix[p][k] = cosine * kp - sine * kq;
            matrix[k][q] = matrix[q][k] = sine * kp + cosine * kq;
          }
          const double vp = vectors[k][p], vq = vectors[k][q];
          vectors[k][p] = cosine * vp - sine * vq;
          vectors[k][q] = sine * vp + cosine * vq;
        }
      }
    }
    if (!changed) break;
  }

  std::array<size_t, 4> order{0, 1, 2, 3};
  std::ranges::sort(order, std::greater{}, [&](size_t i) { return matrix[i][i]; });
  const auto first = order[0], second = order[1];
  if (matrix[first][first] - matrix[second][second] <= roundoff * 128.0)
    return std::nullopt;
  std::array<double, 4> quaternion{vectors[0][first], vectors[1][first], vectors[2][first], vectors[3][first]};
  const double length = std::hypot(std::hypot(quaternion[0], quaternion[1]), std::hypot(quaternion[2], quaternion[3]));
  for (auto& value : quaternion) value /= length;
  const auto [w, x, y, z] = quaternion;
  return SurveyRotation{{{1.0 - 2.0 * (y*y + z*z), 2.0 * (x*y - w*z), 2.0 * (x*z + w*y)},
                         {2.0 * (x*y + w*z), 1.0 - 2.0 * (x*x + z*z), 2.0 * (y*z - w*x)},
                         {2.0 * (x*z - w*y), 2.0 * (y*z + w*x), 1.0 - 2.0 * (x*x + y*y)}}};
}

} // namespace container::util::detail

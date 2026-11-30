#include "Container/utility/SurveyRegistration.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <numbers>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>

namespace container::util {
namespace {

using Rotation = std::array<SitePoint, 3>;
using SymmetricMatrix = std::array<std::array<double, 4>, 4>;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Survey registration: " + std::string(reason));
}

bool Finite(const SitePoint& point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

SitePoint Difference(const SitePoint& point, const SitePoint& origin) {
  return {point[0] - origin[0], point[1] - origin[1], point[2] - origin[2]};
}

double Length(const SitePoint& point) {
  return std::hypot(point[0], point[1], point[2]);
}

SitePoint Cross(const SitePoint& a, const SitePoint& b) {
  return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}

struct AxisAngle {
  double cosine, sine;
};

AxisAngle Angle(double degrees) {
  const double reduced = std::remainder(degrees, 360.0);
  if (reduced == 0.0) return {1.0, 0.0};
  if (reduced == 90.0) return {0.0, 1.0};
  if (reduced == -90.0) return {0.0, -1.0};
  if (std::abs(reduced) == 180.0) return {-1.0, 0.0};
  const double radians = reduced * (std::numbers::pi / 180.0);
  return {std::cos(radians), std::sin(radians)};
}

SiteMatrix RigidMatrix(const Rotation& rows, const SitePoint& translation) {
  return {rows[0][0], rows[1][0], rows[2][0], 0.0,
          rows[0][1], rows[1][1], rows[2][1], 0.0,
          rows[0][2], rows[1][2], rows[2][2], 0.0,
          translation[0], translation[1], translation[2], 1.0};
}

SitePoint Transform(const SiteMatrix& pose, const SitePoint& point) {
  SitePoint result{};
  for (size_t row = 0; row < result.size(); ++row) {
    result[row] = std::fma(pose[row], point[0], std::fma(pose[row + 4], point[1],
        std::fma(pose[row + 8], point[2], pose[row + 12])));
  }
  if (!Finite(result)) Invalid("project coordinates exceed the finite numeric range");
  return result;
}

struct PointPair {
  SitePoint measuredMetres, projectMetres;
  bool checkOnly{};
};

std::vector<PointPair> LandmarkPairs(const SurveyCloud& cloud, const SurveyRegistration& registration) {
  ValidateSurveyProfile(registration.profile);
  if (!Finite(registration.origin)) Invalid("the raw origin must be finite");
  if (registration.landmarks.size() > kMaxSurveyLandmarks) Invalid("too many landmark pairs");
  std::vector<PointPair> pairs;
  pairs.reserve(registration.landmarks.size());
  for (const auto& landmark : registration.landmarks) {
    if (landmark.sampleIndex >= cloud.samples.size()) Invalid("a landmark refers to a missing survey sample");
    if (!Finite(landmark.projectMetres)) Invalid("landmark project coordinates must be finite");
    pairs.push_back({RebasedSurveyMetres(registration.profile, registration.origin,
                                       cloud.samples[landmark.sampleIndex].xyz),
                     landmark.projectMetres, landmark.checkOnly});
  }
  return pairs;
}

struct ResidualTotals {
  size_t count{};
  double maximum{}, scaledSquares{};

  void add(double distance) {
    ++count;
    if (distance > maximum) {
      const double ratio = maximum / distance;
      scaledSquares = 1.0 + scaledSquares * ratio * ratio;
      maximum = distance;
    } else if (maximum > 0.0) {
      const double ratio = distance / maximum;
      scaledSquares += ratio * ratio;
    }
  }

  [[nodiscard]] std::optional<double> rms() const {
    if (!count) return std::nullopt;
    return maximum * std::sqrt(scaledSquares / static_cast<double>(count));
  }
};

SurveyFit Evaluate(const SiteMatrix& pose, std::span<const PointPair> pairs) {
  SurveyFit result{.projectFromRebasedMetres = pose};
  result.residuals.reserve(pairs.size());
  ResidualTotals fitted, heldOut;
  for (const auto& pair : pairs) {
    const auto delta = Difference(Transform(pose, pair.measuredMetres), pair.projectMetres);
    const double distance = Length(delta);
    if (!std::isfinite(distance)) Invalid("a landmark residual exceeds the finite numeric range");
    result.residuals.push_back({delta, distance});
    (pair.checkOnly ? heldOut : fitted).add(distance);
  }
  result.fitRmsMetres = fitted.rms();
  result.checkRmsMetres = heldOut.rms();
  result.maximumMetres = (std::max)(fitted.maximum, heldOut.maximum);
  return result;
}

// Work about a nearby origin and normalize the two clouds independently for
// covariance conditioning. These scales do not become part of the rigid pose.
SitePoint CentreAndNormalize(std::span<SitePoint> points, std::string_view degeneracy) {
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
  if (scale == 0.0) Invalid(degeneracy);

  SitePoint mean{};
  for (auto& point : points) {
    for (size_t axis = 0; axis < point.size(); ++axis) {
      point[axis] = (point[axis] - anchor[axis]) / scale;
      mean[axis] += point[axis] / static_cast<double>(points.size());
    }
  }
  for (auto& point : points) point = Difference(point, mean);
  const auto farthest = std::ranges::max_element(points, {}, Length);
  const double span = Length(*farthest);
  constexpr double rankTolerance = 1e-8;
  if (std::ranges::none_of(points, [&](const SitePoint& point) {
        return Length(Cross(*farthest, point)) > rankTolerance * span * span;
      })) Invalid(degeneracy);

  SitePoint centroid{};
  for (size_t axis = 0; axis < centroid.size(); ++axis)
    centroid[axis] = std::fma(scale, mean[axis], anchor[axis]);
  if (!Finite(centroid)) Invalid("landmark centroids exceed the finite numeric range");
  return centroid;
}

// Horn (1987), closed-form absolute orientation from unit quaternions.
// https://people.csail.mit.edu/bkph/papers/Absolute_Orientation.pdf
SymmetricMatrix HornMatrix(std::span<const SitePoint> source, std::span<const SitePoint> target) {
  Rotation covariance{};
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

std::array<double, 4> DominantQuaternion(SymmetricMatrix matrix) {
  SymmetricMatrix vectors{};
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
    Invalid("the paired landmarks do not determine a unique rigid rotation");
  std::array<double, 4> quaternion{vectors[0][first], vectors[1][first], vectors[2][first], vectors[3][first]};
  const double length = std::hypot(std::hypot(quaternion[0], quaternion[1]), std::hypot(quaternion[2], quaternion[3]));
  for (auto& value : quaternion) value /= length;
  return quaternion;
}

SiteMatrix Solve(std::span<SitePoint> source, std::span<SitePoint> target) {
  const auto from = CentreAndNormalize(source, "survey fit landmarks must be non-collinear");
  const auto to = CentreAndNormalize(target, "project fit landmarks must be non-collinear");
  const auto [w, x, y, z] = DominantQuaternion(HornMatrix(source, target));
  const Rotation rotation{{{1.0 - 2.0 * (y*y + z*z), 2.0 * (x*y - w*z), 2.0 * (x*z + w*y)},
                           {2.0 * (x*y + w*z), 1.0 - 2.0 * (x*x + z*z), 2.0 * (y*z - w*x)},
                           {2.0 * (x*z - w*y), 2.0 * (y*z + w*x), 1.0 - 2.0 * (x*x + y*y)}}};
  auto pose = RigidMatrix(rotation, to);
  const auto translation = Transform(pose, {-from[0], -from[1], -from[2]});
  for (size_t row = 0; row < translation.size(); ++row) pose[12 + row] = translation[row];
  if (!IsRigidSiteTransform(pose)) Invalid("the landmark solution is not a finite rigid pose");
  return pose;
}

} // namespace

void ValidateSurveyProfile(const SurveyProfile& profile) {
  if (profile.axes != SurveyAxisOrder::XyzYUp && profile.axes != SurveyAxisOrder::EastingNorthingHeight)
    Invalid("unknown survey axis order");
  if (!std::isfinite(profile.metresPerUnit) || profile.metresPerUnit <= 0.0)
    Invalid("survey units require a positive finite metre scale");
}

SitePoint RebasedSurveyMetres(const SurveyProfile& profile, SitePoint origin, SitePoint xyz) {
  ValidateSurveyProfile(profile);
  if (!Finite(origin) || !Finite(xyz)) Invalid("raw survey coordinates must be finite");
  auto offset = Difference(xyz, origin);
  for (size_t axis = 0; axis < offset.size(); ++axis) {
    if (std::isfinite(offset[axis])) {
      offset[axis] *= profile.metresPerUnit;
    } else {
      offset[axis] = std::fma(xyz[axis], profile.metresPerUnit, -origin[axis] * profile.metresPerUnit);
    }
  }
  if (!Finite(offset)) Invalid("rebased coordinates exceed the finite metre range");
  if (profile.axes == SurveyAxisOrder::EastingNorthingHeight) return {offset[0], offset[2], -offset[1]};
  return offset;
}

SiteMatrix MakeSurveyPose(SitePoint translationMetres, SitePoint rotationDegrees) {
  if (!Finite(translationMetres) || !Finite(rotationDegrees)) Invalid("supplied pose values must be finite");
  const auto [cx, sx] = Angle(rotationDegrees[0]);
  const auto [cy, sy] = Angle(rotationDegrees[1]);
  const auto [cz, sz] = Angle(rotationDegrees[2]);
  const Rotation rotation{{{cz*cy, cz*sy*sx - sz*cx, cz*sy*cx + sz*sx},
                           {sz*cy, sz*sy*sx + cz*cx, sz*sy*cx - cz*sx},
                           {-sy, cy*sx, cy*cx}}};
  return RigidMatrix(rotation, translationMetres);
}

SitePoint SurveyProjectPoint(const SurveyRegistration& registration, SitePoint xyz) {
  if (!IsRigidSiteTransform(registration.projectFromRebasedMetres)) Invalid("a proper rigid pose is required");
  return Transform(registration.projectFromRebasedMetres, RebasedSurveyMetres(registration.profile, registration.origin, xyz));
}

SurveyFit FitSurveyLandmarks(const SurveyCloud& cloud, const SurveyRegistration& registration) {
  const auto pairs = LandmarkPairs(cloud, registration);
  std::vector<SitePoint> source, target;
  for (const auto& pair : pairs) {
    if (pair.checkOnly) continue;
    source.push_back(pair.measuredMetres);
    target.push_back(pair.projectMetres);
  }
  if (source.size() < 3) Invalid("select at least three non-collinear fit landmarks");
  return Evaluate(Solve(source, target), pairs);
}

SurveyFit EvaluateSurveyLandmarks(const SurveyCloud& cloud, const SurveyRegistration& registration) {
  if (!IsRigidSiteTransform(registration.projectFromRebasedMetres)) Invalid("a proper rigid pose is required");
  return Evaluate(registration.projectFromRebasedMetres, LandmarkPairs(cloud, registration));
}

std::vector<uint32_t> SurveyDisplayIndices(size_t sampleCount, size_t limit) {
  const size_t count = (std::min)(sampleCount, limit);
  if (!count) return {};
  if (sampleCount - 1 > std::numeric_limits<uint32_t>::max()) Invalid("the preview sample range is too large");
  if (count == 1) return {0};
  std::vector<uint32_t> indices;
  indices.reserve(count);
  const uint64_t last = sampleCount - 1;
  for (size_t i = 0; i < count; ++i)
    indices.push_back(static_cast<uint32_t>(uint64_t(i) * last / (count - 1)));
  return indices;
}

} // namespace container::util

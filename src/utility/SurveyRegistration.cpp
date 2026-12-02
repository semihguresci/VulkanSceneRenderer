#include "Container/utility/SurveyRegistration.h"
#include "SurveyLandmarkMath.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <stdexcept>
#include <string>
#include <string_view>

namespace container::util {
namespace {

using Rotation = detail::SurveyRotation;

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

SitePoint CentreAndNormalize(std::span<SitePoint> points, std::string_view degeneracy) {
  const auto normalized = detail::NormalizeSurveyControls(points);
  if (!(normalized.transverseFraction > detail::kSurveyCollinearityTolerance)) Invalid(degeneracy);
  if (!Finite(normalized.centroid)) Invalid("landmark centroids exceed the finite numeric range");
  return normalized.centroid;
}

SiteMatrix Solve(std::span<SitePoint> source, std::span<SitePoint> target) {
  const auto from = CentreAndNormalize(source, "survey fit landmarks must be non-collinear");
  const auto to = CentreAndNormalize(target, "project fit landmarks must be non-collinear");
  const auto rotation = detail::SolveSurveyRotation(source, target);
  if (!rotation) Invalid("the paired landmarks do not determine a unique rigid rotation");
  auto pose = RigidMatrix(*rotation, to);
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

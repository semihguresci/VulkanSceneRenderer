#include "Container/utility/NeuralCaptureRegistration.h"
#include "SurveyLandmarkMath.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string_view>

namespace container::util {
namespace {

using detail::SurveyControlNormalization;
using detail::SurveyDifference;
using detail::SurveyRotation;

[[noreturn]] void Invalid(std::string_view reason) {
  throw std::invalid_argument("Neural capture registration: " + std::string(reason));
}

bool Finite(const SitePoint& point) {
  return std::ranges::all_of(point, [](double value) { return std::isfinite(value); });
}

double SimilarityScale(const NeuralCaptureTransform& transform) {
  if (!Finite(transform.sourceOrigin)) Invalid("the source origin must be finite");
  auto unitPose = transform.projectFromRebasedSource;
  const double scale = std::hypot(unitPose[0], unitPose[1], unitPose[2]);
  if (!std::isfinite(scale) || scale <= 0.0) Invalid("the transform needs a positive finite scale");
  for (size_t column = 0; column < 3; ++column)
    for (size_t row = 0; row < 3; ++row)
      unitPose[column * 4 + row] /= scale;
  if (!IsRigidSiteTransform(unitPose))
    Invalid("the transform must be a proper rotation, uniform positive scale and translation");
  return scale;
}

SitePoint Rebase(SitePoint source, SitePoint origin) {
  if (!Finite(source)) Invalid("source coordinates must be finite");
  const auto rebased = SurveyDifference(source, origin);
  if (!Finite(rebased)) Invalid("rebased coordinates exceed the finite numeric range");
  return rebased;
}

double TransformComponent(const SiteMatrix& matrix, const SitePoint& offset, size_t row, double relativeTo = 0.0) {
  return std::fma(matrix[row], offset[0], std::fma(matrix[4 + row], offset[1],
      std::fma(matrix[8 + row], offset[2], matrix[12 + row] - relativeTo)));
}

struct FitControls {
  std::vector<SitePoint> source, target;
  SurveyControlNormalization sourceNormal, targetNormal;

  [[nodiscard]] double transverseFraction() const {
    return (std::min)(sourceNormal.transverseFraction, targetNormal.transverseFraction);
  }
};

FitControls PrepareControls(std::span<const NeuralCaptureControl> controls, SitePoint origin) {
  if (!Finite(origin)) Invalid("the source origin must be finite");
  if (controls.size() > kMaxSiteChecks) Invalid("too many control-point pairs");
  FitControls points;
  for (const auto& control : controls) {
    const auto offset = Rebase(control.source, origin);
    if (!Finite(control.projectMetres)) Invalid("project control coordinates must be finite");
    if (control.checkOnly) continue;
    points.source.push_back(offset);
    points.target.push_back(control.projectMetres);
  }
  if (points.source.size() >= 3) {
    points.sourceNormal = detail::NormalizeSurveyControls(points.source);
    points.targetNormal = detail::NormalizeSurveyControls(points.target);
    if (!Finite(points.sourceNormal.centroid) || !Finite(points.targetNormal.centroid))
      Invalid("control-point centroids exceed the finite numeric range");
  }
  return points;
}

std::string GeometryDiagnostic(const FitControls& points) {
  if (points.source.size() < 3) return "At least three non-collinear fit controls are required.";
  if (points.transverseFraction() <= detail::kSurveyCollinearityTolerance)
    return "Fit controls are coincident or collinear in the source or the project.";
  constexpr double weakTransverseFraction = 1e-3;
  if (points.transverseFraction() < weakTransverseFraction)
    return "Fit controls are nearly collinear. Add controls farther from the main baseline.";
  return {};
}

std::string HeightDiagnostic(NeuralCaptureHeightStatus status) {
  switch (status) {
  case NeuralCaptureHeightStatus::Compatible: return {};
  case NeuralCaptureHeightStatus::Unknown: return "The capture or site height reference is unknown.";
  case NeuralCaptureHeightStatus::Mismatch: return "The capture and site use incompatible height references.";
  }
  Invalid("unknown height reference status");
}

struct DistanceTotals {
  double maximum{}, scaledSquares{};

  void add(double distance) {
    if (distance > maximum) {
      const double ratio = maximum / distance;
      scaledSquares = 1.0 + scaledSquares * ratio * ratio;
      maximum = distance;
    } else if (maximum > 0.0) {
      const double ratio = distance / maximum;
      scaledSquares += ratio * ratio;
    }
  }

  [[nodiscard]] double rms(size_t count) const {
    return maximum * std::sqrt(scaledSquares / static_cast<double>(count));
  }
};

struct ResidualTotals {
  size_t count{};
  DistanceTotals horizontal, vertical;

  void add(const NeuralCaptureControlResidual& residual) {
    ++count;
    horizontal.add(residual.horizontalMetres);
    if (residual.verticalMetres) vertical.add(std::abs(*residual.verticalMetres));
  }

  [[nodiscard]] NeuralCaptureResidualTotals summarize(bool checkHeights) const {
    if (count == 0) return {};
    NeuralCaptureResidualTotals result{.count = count, .horizontalRmsMetres = horizontal.rms(count),
                                      .horizontalMaximumMetres = horizontal.maximum};
    if (checkHeights) {
      result.verticalRmsMetres = vertical.rms(count);
      result.verticalMaximumMetres = vertical.maximum;
    }
    return result;
  }
};

NeuralCaptureFit Evaluate(std::span<const NeuralCaptureControl> controls, const NeuralCaptureTransform& transform,
                          const FitControls& fitControls, NeuralCaptureHeightStatus heightStatus) {
  NeuralCaptureFit report{.transform = transform, .scaleMetresPerUnit = SimilarityScale(transform)};
  report.geometryDiagnostic = GeometryDiagnostic(fitControls);
  report.weakGeometry = !report.geometryDiagnostic.empty();
  report.verticalDiagnostic = HeightDiagnostic(heightStatus);
  const bool checkHeights = heightStatus == NeuralCaptureHeightStatus::Compatible;
  const auto& matrix = transform.projectFromRebasedSource;
  ResidualTotals fit, check;
  report.residuals.reserve(controls.size());
  for (const auto& control : controls) {
    const auto offset = Rebase(control.source, transform.sourceOrigin);
    // Subtract the known project point before adding the rotated offset to
    // retain small residuals at large projected coordinates.
    const double x = TransformComponent(matrix, offset, 0, control.projectMetres[0]);
    const double z = TransformComponent(matrix, offset, 2, control.projectMetres[2]);
    const double horizontal = std::hypot(x, z);
    if (!std::isfinite(horizontal)) Invalid("a horizontal residual exceeds the finite numeric range");
    NeuralCaptureControlResidual residual{.deltaXMetres = x, .deltaZMetres = z, .horizontalMetres = horizontal};
    if (checkHeights) {
      const double height = TransformComponent(matrix, offset, 1, control.projectMetres[1]);
      if (!std::isfinite(height)) Invalid("a vertical residual exceeds the finite numeric range");
      residual.verticalMetres = height;
    }
    report.residuals.push_back(residual);
    (control.checkOnly ? check : fit).add(residual);
  }
  report.fit = fit.summarize(checkHeights);
  report.check = check.summarize(checkHeights);
  return report;
}

double FitScale(const FitControls& points, const SurveyRotation& rotation) {
  // The least-squares positive scale from already centred points. Undo the
  // independent normalizations with exponents so no intermediate ratio overflows.
  double covariance = 0.0, scatter = 0.0;
  for (size_t i = 0; i < points.source.size(); ++i) {
    const auto& source = points.source[i];
    for (size_t row = 0; row < 3; ++row) {
      const auto& axis = rotation[row];
      const double aligned = std::fma(axis[0], source[0], std::fma(axis[1], source[1], axis[2] * source[2]));
      covariance = std::fma(aligned, points.target[i][row], covariance);
      scatter = std::fma(source[row], source[row], scatter);
    }
  }
  int sourceExponent, targetExponent;
  const double sourceScale = std::frexp(points.sourceNormal.scale, &sourceExponent);
  const double targetScale = std::frexp(points.targetNormal.scale, &targetExponent);
  const double scale = std::scalbn((covariance / scatter) * (targetScale / sourceScale),
                                  targetExponent - sourceExponent);
  if (!std::isfinite(scale) || scale <= 0.0) Invalid("the controls do not determine a finite positive scale");
  return scale;
}

} // namespace

void ValidateNeuralCaptureTransform(const NeuralCaptureTransform& transform) {
  (void)SimilarityScale(transform);
}

SitePoint NeuralCaptureProjectPoint(const NeuralCaptureTransform& transform, SitePoint source) {
  ValidateNeuralCaptureTransform(transform);
  const auto offset = Rebase(source, transform.sourceOrigin);
  const auto& matrix = transform.projectFromRebasedSource;
  const SitePoint project{TransformComponent(matrix, offset, 0), TransformComponent(matrix, offset, 1),
                         TransformComponent(matrix, offset, 2)};
  if (!Finite(project)) Invalid("project coordinates exceed the finite numeric range");
  return project;
}

NeuralCaptureFit FitNeuralCaptureControls(std::span<const NeuralCaptureControl> controls, SitePoint sourceOrigin,
                                          NeuralCaptureHeightStatus heightStatus) {
  const auto points = PrepareControls(controls, sourceOrigin);
  if (points.source.size() < 3) Invalid("at least three non-collinear fit controls are required");
  if (points.transverseFraction() <= detail::kSurveyCollinearityTolerance)
    Invalid("fit controls must be non-collinear in the source and the project");
  const auto rotation = detail::SolveSurveyRotation(points.source, points.target);
  if (!rotation) Invalid("the paired controls do not determine a unique proper rotation");
  const double scale = FitScale(points, *rotation);
  NeuralCaptureTransform transform{.sourceOrigin = sourceOrigin};
  auto& matrix = transform.projectFromRebasedSource;
  const auto negativeCentroid = SurveyDifference({}, points.sourceNormal.centroid);
  for (size_t row = 0; row < 3; ++row) {
    for (size_t column = 0; column < 3; ++column)
      matrix[column * 4 + row] = (*rotation)[row][column] * scale;
    matrix[12 + row] = points.targetNormal.centroid[row];
    matrix[12 + row] = TransformComponent(matrix, negativeCentroid, row);
  }
  return Evaluate(controls, transform, points, heightStatus);
}

NeuralCaptureFit EvaluateNeuralCaptureControls(std::span<const NeuralCaptureControl> controls,
                                                const NeuralCaptureTransform& transform,
                                                NeuralCaptureHeightStatus heightStatus) {
  return Evaluate(controls, transform, PrepareControls(controls, transform.sourceOrigin), heightStatus);
}

} // namespace container::util

#include "Container/utility/NeuralCaptureRegistration.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

using HeightStatus = NeuralCaptureHeightStatus;

TEST(NeuralCaptureRegistration, FitsSurveyedScaleAndOrientationBeforeReportingWithheldError) {
  const SitePoint origin{450'000'000.125, 5'410'000'000.25, 30'000.5};
  const SitePoint projectOrigin{450'000.25, 35.5, -5'410'000.125};
  constexpr double scale = 0.125;
  const auto offsets = std::array{SitePoint{}, SitePoint{10, 4, 12}, SitePoint{0, 10, 32},
                                  SitePoint{-8, 24, 4}, SitePoint{14, 18, -6}};
  std::array<NeuralCaptureControl, offsets.size()> controls{};
  for (size_t i = 0; i < offsets.size(); ++i) {
    const auto [x, y, z] = offsets[i];
    controls[i] = {{origin[0] + x, origin[1] + y, origin[2] + z},
                   {projectOrigin[0] + scale * z, projectOrigin[1] + scale * x, projectOrigin[2] + scale * y},
                   i == offsets.size() - 1};
  }
  const auto perfect = FitNeuralCaptureControls(controls, origin, HeightStatus::Compatible);
  controls.back().projectMetres[0] -= 0.03;
  controls.back().projectMetres[1] += 0.24;
  controls.back().projectMetres[2] -= 0.04;
  const auto displaced = FitNeuralCaptureControls(controls, origin, HeightStatus::Compatible);
  EXPECT_EQ(displaced.transform, perfect.transform);
  EXPECT_NEAR(displaced.scaleMetresPerUnit, scale, 1e-12);
  EXPECT_FALSE(displaced.weakGeometry);
  EXPECT_EQ(displaced.fit.count, 4u);
  EXPECT_EQ(displaced.check.count, 1u);
  ASSERT_TRUE(displaced.fit.horizontalRmsMetres && displaced.fit.verticalRmsMetres);
  EXPECT_LT(*displaced.fit.horizontalRmsMetres, 1e-8);
  EXPECT_LT(*displaced.fit.verticalRmsMetres, 1e-8);
  ASSERT_TRUE(displaced.check.horizontalRmsMetres && displaced.check.verticalRmsMetres);
  EXPECT_NEAR(*displaced.check.horizontalRmsMetres, 0.05, 1e-8);
  EXPECT_NEAR(*displaced.check.verticalRmsMetres, 0.24, 1e-8);
  ASSERT_TRUE(displaced.residuals.back().verticalMetres);
  EXPECT_NEAR(*displaced.residuals.back().verticalMetres, -0.24, 1e-8);

  const auto point = NeuralCaptureProjectPoint(perfect.transform,
      {origin[0] + 8.25, origin[1] - 16.5, origin[2] + 32.125});
  EXPECT_NEAR(point[0], projectOrigin[0] + scale * 32.125, 1e-8);
  EXPECT_NEAR(point[1], projectOrigin[1] + scale * 8.25, 1e-8);
  EXPECT_NEAR(point[2], projectOrigin[2] - scale * 16.5, 1e-8);

  for (const auto status : {HeightStatus::Unknown, HeightStatus::Mismatch}) {
    const auto unqualified = EvaluateNeuralCaptureControls(controls, perfect.transform, status);
    EXPECT_EQ(unqualified.check.horizontalRmsMetres, displaced.check.horizontalRmsMetres);
    EXPECT_FALSE(unqualified.check.verticalRmsMetres);
    EXPECT_FALSE(unqualified.residuals.back().verticalMetres);
    EXPECT_FALSE(unqualified.verticalDiagnostic.empty());
  }
}

TEST(NeuralCaptureRegistration, SolvesThreePlanarPairsWithHalfTurn) {
  const std::array<NeuralCaptureControl, 3> controls{{
      {{0, 0, 0}, {8, 5, 3}}, {{4, 0, 0}, {-2, 5, 3}}, {{0, 0, 2}, {8, 5, -2}},
  }};
  const auto fit = FitNeuralCaptureControls(controls, {}, HeightStatus::Compatible);
  EXPECT_NEAR(fit.scaleMetresPerUnit, 2.5, 1e-13);
  const auto projected = NeuralCaptureProjectPoint(fit.transform, {2, 1, 1});
  EXPECT_NEAR(projected[0], 3.0, 1e-13);
  EXPECT_NEAR(projected[1], 7.5, 1e-13);
  EXPECT_NEAR(projected[2], 0.5, 1e-13);
  EXPECT_FALSE(fit.check.horizontalRmsMetres);
}

TEST(NeuralCaptureRegistration, ReportsWeakGeometryAndRejectsMissingOrCollinearFitControls) {
  std::array<NeuralCaptureControl, 3> controls{{
      {{0, 0, 0}, {0, 0, 0}}, {{1000, 0, 0}, {2000, 0, 0}}, {{500, 0.02, 0}, {1000, 0.04, 0}},
  }};
  const auto fit = FitNeuralCaptureControls(controls, {}, HeightStatus::Compatible);
  EXPECT_TRUE(fit.weakGeometry);
  EXPECT_FALSE(fit.geometryDiagnostic.empty());
  EXPECT_NEAR(fit.scaleMetresPerUnit, 2.0, 1e-13);
  EXPECT_TRUE(EvaluateNeuralCaptureControls(controls, fit.transform, HeightStatus::Compatible).weakGeometry);

  controls.back().checkOnly = true;
  EXPECT_THROW((void)FitNeuralCaptureControls(controls, {}, HeightStatus::Compatible), std::invalid_argument);
  controls.back().checkOnly = false;
  controls.back().source[1] = 0;
  EXPECT_THROW((void)FitNeuralCaptureControls(controls, {}, HeightStatus::Compatible), std::invalid_argument);
  controls.back().source[1] = 0.02;
  controls.back().projectMetres[1] = 0;
  EXPECT_THROW((void)FitNeuralCaptureControls(controls, {}, HeightStatus::Compatible), std::invalid_argument);
}

TEST(NeuralCaptureRegistration, ValidatesSuppliedSimilarityAndAllowsNoControlReceipts) {
  const NeuralCaptureTransform transform{.sourceOrigin = {40, 100, -25},
      .projectFromRebasedSource = {0, 0, 0.25, 0, 0, 0.25, 0, 0, -0.25, 0, 0, 0, 12, 4, -10, 1}};
  const auto report = EvaluateNeuralCaptureControls({}, transform, HeightStatus::Unknown);
  EXPECT_EQ(report.scaleMetresPerUnit, 0.25);
  EXPECT_FALSE(report.fit.horizontalRmsMetres);
  EXPECT_TRUE(report.residuals.empty());
  EXPECT_TRUE(report.weakGeometry);
  EXPECT_EQ(NeuralCaptureProjectPoint(transform, {42, 104, -19}), (SitePoint{10.5, 5, -9.5}));
  const auto invalidCoefficient = [&](size_t index, double coefficient) {
    auto invalid = transform;
    invalid.projectFromRebasedSource[index] = coefficient;
    EXPECT_THROW(ValidateNeuralCaptureTransform(invalid), std::invalid_argument);
  };
  invalidCoefficient(2, 0.0);
  invalidCoefficient(5, -0.25);
  invalidCoefficient(5, 0.5);
  invalidCoefficient(4, 0.15);
  invalidCoefficient(3, 0.01);
  invalidCoefficient(12, std::numeric_limits<double>::infinity());
}

} // namespace
} // namespace container::util

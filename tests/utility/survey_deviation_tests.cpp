#include "Container/utility/SurveyDeviation.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

SurveyRegistration IdentityRegistration(const SurveyCloud& cloud) {
  const SitePoint origin = cloud.samples.front().xyz;
  return {.surveyFingerprint = cloud.fingerprint, .profile = {SurveyAxisOrder::XyzYUp, 1.0},
          .origin = origin, .projectFromRebasedMetres = MakeSurveyPose(origin, {}),
          .method = SurveyRegistrationMethod::Manual};
}

void AddSquare(std::vector<SurveyDeviationTriangle>& triangles, uint32_t index, double x, double y, double z) {
  const SitePoint a{x, y, z}, b{x + 2.0, y, z}, c{x + 2.0, y + 2.0, z}, d{x, y + 2.0, z};
  triangles.push_back({{a, b, c}, index});
  triangles.push_back({{a, c, d}, index});
}

void AddSurveyGrid(SurveyCloud& cloud, double x, double y, double z, uint32_t edge) {
  const double step = 2.0 / static_cast<double>(edge - 1);
  for (uint32_t row = 0; row < edge; ++row) {
    for (uint32_t column = 0; column < edge; ++column)
      cloud.samples.push_back({{x + column * step, y + row * step, z}, {}});
  }
}

void ExpectPointNear(const SitePoint& actual, const SitePoint& expected, double tolerance = 1e-12) {
  for (size_t axis = 0; axis < actual.size(); ++axis)
    EXPECT_NEAR(actual[axis], expected[axis], tolerance) << "axis " << axis;
}

TEST(SurveyDeviation, RecoversTwentyMillimetresAndSeparatesUnknownFromTolerance) {
  const std::vector<SurveyDeviationOccurrence> elements{{"ifc:A", "A", "Offset wall"},
      {"ifc:B", "B", "In-tolerance wall"}, {"ifc:C", "C", "Unscanned wall"}};
  std::vector<SurveyDeviationTriangle> triangles;
  AddSquare(triangles, 0, 0, 0, 0);
  AddSquare(triangles, 1, 5, 0, 0);
  AddSquare(triangles, 2, 10, 0, 0);
  SurveyCloud cloud;
  AddSurveyGrid(cloud, 0, 0, 0.02, 21);
  AddSurveyGrid(cloud, 5, 0, -0.004, 21);
  const auto outlier = static_cast<uint32_t>(cloud.samples.size());
  cloud.samples.push_back({{1, 1, 0.48}, {}});
  cloud.samples.push_back({{100, 100, 100}, {}});
  const auto registration = IdentityRegistration(cloud);
  const auto result = BuildSurveyDeviation(cloud, registration, elements, triangles, {});

  ASSERT_EQ(result.elements.size(), 3u);
  ASSERT_EQ(result.samples.size(), cloud.samples.size());
  EXPECT_EQ(result.matchedSampleCount, 883u);
  EXPECT_EQ(result.unmatchedSampleCount, 1u);
  EXPECT_EQ(result.ambiguousSampleCount, 0u);
  EXPECT_FALSE(result.samples.back().match);
  const auto& offset = result.elements[0];
  ASSERT_TRUE(offset.medianMetres && offset.p95Metres && offset.maximumMetres);
  EXPECT_NEAR(*offset.medianMetres, 0.020, 1e-12);
  EXPECT_NEAR(*offset.p95Metres, 0.020, 1e-12);
  EXPECT_NEAR(*offset.maximumMetres, 0.480, 1e-12);
  EXPECT_EQ(offset.sampleCount, 442u);
  EXPECT_EQ(offset.aboveToleranceCount, 442u);
  EXPECT_EQ(offset.representativeSampleIndex, outlier);
  EXPECT_EQ(result.elementSampleIndices[offset.sampleIndexOffset], 0u);
  EXPECT_EQ(result.elementSampleIndices[offset.sampleIndexOffset + offset.sampleCount - 1], outlier);
  const auto& evidence = result.samples[outlier];
  ASSERT_TRUE(evidence.match);
  EXPECT_EQ(evidence.match->occurrenceIndex, 0u);
  ExpectPointNear(evidence.projectMetres, {1, 1, 0.48});
  ExpectPointNear(evidence.match->surfaceMetres, {1, 1, 0});
  EXPECT_NEAR(offset.observedAreaSquareMetres, 4.0, 1e-9);

  const auto& inTolerance = result.elements[1];
  ASSERT_TRUE(inTolerance.medianMetres);
  EXPECT_NEAR(*inTolerance.medianMetres, 0.004, 1e-12);
  EXPECT_EQ(inTolerance.aboveToleranceCount, 0u);
  EXPECT_EQ(inTolerance.sampleCount, 441u);
  EXPECT_NEAR(inTolerance.observedAreaSquareMetres, 4.0, 1e-9);

  const auto& unknown = result.elements[2];
  EXPECT_FALSE(unknown.medianMetres || unknown.p95Metres || unknown.maximumMetres);
  EXPECT_FALSE(unknown.representativeSampleIndex);
  EXPECT_EQ(unknown.sampleCount, 0u);
  EXPECT_GT(unknown.probeCount, 0u);
  EXPECT_EQ(unknown.observedProbeCount, 0u);
  EXPECT_DOUBLE_EQ(unknown.observedAreaSquareMetres, 0.0);
  EXPECT_DOUBLE_EQ(unknown.totalAreaSquareMetres, 4.0);
}

TEST(SurveyDeviation, FindsAnalyticFaceEdgeAndVertexDistancesAtLargeCoordinates) {
  const SitePoint datum{1'000'000, 5'000'000, 250};
  const auto point = [&](double x, double y, double z) {
    return SitePoint{datum[0] + x, datum[1] + y, datum[2] + z};
  };
  const std::array triangles{SurveyDeviationTriangle{{point(0, 0, 0), point(1, 0, 0), point(0, 1, 0)}, 0}};
  const SurveyCloud cloud{.samples = {{point(0.25, 0.25, -0.2), {}},
      {point(0.8, 0.8, 0.2), {}}, {point(-1, -2, 0.25), {}}}};
  const auto result = BuildSurveyDeviation(cloud, IdentityRegistration(cloud), {{"A", {}, {}}}, triangles,
                                           {.searchRadiusMetres = 3.0});
  ASSERT_EQ(result.matchedSampleCount, 3u);
  const std::array expected{point(0.25, 0.25, 0), point(0.5, 0.5, 0), point(0, 0, 0)};
  const std::array distances{0.2, std::sqrt(0.22), 2.25};
  for (size_t i = 0; i < expected.size(); ++i) {
    ASSERT_TRUE(result.samples[i].match);
    ExpectPointNear(result.samples[i].match->surfaceMetres, expected[i], 2e-9);
    EXPECT_NEAR(result.samples[i].match->distanceMetres, distances[i], 2e-9);
  }
}

TEST(SurveyDeviation, FlagsDifferentOccurrencesAndDoesNotShareTheirCoverage) {
  std::vector<SurveyDeviationTriangle> triangles;
  AddSquare(triangles, 0, 0, 0, 0);
  AddSquare(triangles, 1, 0, 0, 0.04);
  const SurveyCloud cloud{.samples = {{{1, 1, 0.02}, {}}, {{1, 1, 0.002}, {}}}};
  const auto result = BuildSurveyDeviation(cloud, IdentityRegistration(cloud),
      {{"first", {}, {}}, {"second", {}, {}}}, triangles, {});

  EXPECT_EQ(result.ambiguousSampleCount, 1u);
  EXPECT_EQ(result.matchedSampleCount, 1u);
  ASSERT_TRUE(result.samples[0].match && result.samples[0].competingMatch);
  EXPECT_EQ(result.samples[0].match->occurrenceIndex, 0u);
  EXPECT_EQ(result.samples[0].competingMatch->occurrenceIndex, 1u);
  EXPECT_NEAR(result.samples[0].match->distanceMetres, 0.02, 1e-12);
  EXPECT_NEAR(result.samples[0].competingMatch->distanceMetres, 0.02, 1e-12);
  ASSERT_TRUE(result.samples[1].match);
  EXPECT_FALSE(result.samples[1].competingMatch);
  EXPECT_EQ(result.elements[0].sampleCount, 1u);
  EXPECT_EQ(result.elements[1].sampleCount, 0u);
  EXPECT_EQ(result.elements[0].ambiguousCount, 1u);
  EXPECT_EQ(result.elements[1].ambiguousCount, 1u);
  EXPECT_GT(result.elements[0].observedProbeCount, 0u);
  EXPECT_EQ(result.elements[1].observedProbeCount, 0u);
}

TEST(SurveyDeviation, IncludesTheCoverageRadiusBoundaryAndExcludesPointsBeyondIt) {
  const std::array triangles{SurveyDeviationTriangle{{SitePoint{0, 0, 0}, SitePoint{3, 0, 0}, SitePoint{0, 3, 0}}, 0}};
  const SurveyDeviationSettings settings{.coverageRadiusMetres = 5.0, .searchRadiusMetres = 6.0};
  const auto covered = [&](double distance) {
    const SurveyCloud cloud{.samples = {{{1, 1, distance}, {}}}};
    return BuildSurveyDeviation(cloud, IdentityRegistration(cloud), {{"wall", {}, {}}}, triangles, settings);
  };
  const auto on = covered(5.0);
  const auto outside = covered(5.00001);
  ASSERT_EQ(on.coverage.size(), 1u);
  ASSERT_EQ(outside.coverage.size(), 1u);
  EXPECT_TRUE(on.coverage[0].observed);
  EXPECT_FALSE(outside.coverage[0].observed);
  EXPECT_EQ(outside.matchedSampleCount, 1u);
}

TEST(SurveyDeviation, RejectsStaleInputsAndSettingsAndSupportsCancellation) {
  std::vector<SurveyDeviationTriangle> triangles;
  AddSquare(triangles, 0, 0, 0, 0);
  const SurveyCloud cloud{.samples = {{{0, 0, 0}, {}}}};
  auto registration = IdentityRegistration(cloud);
  EXPECT_THROW((void)BuildSurveyDeviation(cloud, registration, {{"wall", {}, {}}}, triangles,
      {.coverageRadiusMetres = std::numeric_limits<double>::infinity()}), std::invalid_argument);
  EXPECT_THROW((void)BuildSurveyDeviation(cloud, registration, {{"same", {}, {}}, {"same", {}, {}}}, triangles, {}),
      std::invalid_argument);
  std::stop_source cancelled;
  cancelled.request_stop();
  EXPECT_THROW((void)BuildSurveyDeviation(cloud, registration, {{"wall", {}, {}}}, triangles, {}, cancelled.get_token()),
      ModelImportCancelled);
  registration.origin[0] += 1;
  EXPECT_THROW((void)BuildSurveyDeviation(cloud, registration, {{"wall", {}, {}}}, triangles, {}), std::invalid_argument);
}

TEST(SurveyDeviation, RecordsRuntimeAndWorkingMemoryForMoreThanOneHundredThousandSamples) {
  std::vector<SurveyDeviationOccurrence> elements;
  std::vector<SurveyDeviationTriangle> triangles;
  SurveyCloud cloud;
  for (uint32_t row = 0; row < 16; ++row) {
    for (uint32_t column = 0; column < 16; ++column) {
      const auto index = static_cast<uint32_t>(elements.size());
      elements.push_back({"wall " + std::to_string(index), {}, {}});
      AddSquare(triangles, index, column * 4.0, row * 4.0, 0.0);
      AddSurveyGrid(cloud, column * 4.0, row * 4.0, 0.02, 20);
    }
  }
  const auto result = BuildSurveyDeviation(cloud, IdentityRegistration(cloud), std::move(elements), triangles,
                                           {.coverageRadiusMetres = 0.20});
  EXPECT_EQ(result.samples.size(), 102'400u);
  EXPECT_EQ(result.matchedSampleCount, result.samples.size());
  EXPECT_EQ(result.triangleCount, 512u);
  EXPECT_EQ(result.coverage.size(), 102'400u);
  EXPECT_GT(result.elapsedMilliseconds, 0.0);
  EXPECT_GE(result.estimatedPeakBytes, result.samples.size() * sizeof(SurveyDeviationSample));
  RecordProperty("point_count", static_cast<int>(result.samples.size()));
  RecordProperty("elapsed_ms", std::to_string(result.elapsedMilliseconds));
  RecordProperty("estimated_peak_bytes", std::to_string(result.estimatedPeakBytes));
}

TEST(SurveyDeviation, LimitsDesignProbeDensityWithoutChangingTheEvidenceRadius) {
  std::vector<SurveyDeviationTriangle> triangles;
  AddSquare(triangles, 0, 0, 0, 0);
  const SurveyCloud cloud{.samples = {{{0, 0, 30}, {}}}};
  const SurveyDeviationSettings settings{.coverageRadiusMetres = 0.001};
  const auto result = BuildSurveyDeviation(cloud, IdentityRegistration(cloud), {{"wall", {}, {}}}, triangles, settings);
  EXPECT_DOUBLE_EQ(result.settings.coverageRadiusMetres, settings.coverageRadiusMetres);
  EXPECT_GT(result.coverageTargetAreaSquareMetres,
            0.25 * settings.coverageRadiusMetres * settings.coverageRadiusMetres);
  EXPECT_LE(result.coverage.size(), kMaxSurveyCoverageProbes);
  EXPECT_EQ(result.elements[0].observedProbeCount, 0u);
  EXPECT_DOUBLE_EQ(result.elements[0].totalAreaSquareMetres, 4.0);
}

} // namespace
} // namespace container::util

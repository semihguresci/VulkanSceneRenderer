#include "Container/utility/SurveyRegistration.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace container::util {
namespace {

void ExpectPointNear(const SitePoint& actual, const SitePoint& expected, double tolerance = 1e-10) {
  for (size_t axis = 0; axis < actual.size(); ++axis)
    EXPECT_NEAR(actual[axis], expected[axis], tolerance) << "axis " << axis;
}

TEST(SurveyRegistration, RebasesMillimetresBeforeApplyingTheDeclaredAxes) {
  const SitePoint origin{450'000'000.125, 5'410'000'000.25, 25'000.5};
  const SitePoint raw{origin[0] + 4.25, origin[1] - 18.5, origin[2] + 3.125};
  const SurveyProfile projected{SurveyAxisOrder::EastingNorthingHeight, 0.001};
  ExpectPointNear(RebasedSurveyMetres(projected, origin, raw), {0.00425, 0.003125, 0.0185}, 1e-14);
  const SurveyProfile xyz{SurveyAxisOrder::XyzYUp, 0.001};
  ExpectPointNear(RebasedSurveyMetres(xyz, origin, raw), {0.00425, -0.0185, 0.003125}, 1e-14);
  EXPECT_EQ(RebasedSurveyMetres(projected, origin, origin), SitePoint{});
}

TEST(SurveyRegistration, SuppliedPoseUsesXThenYThenZAndLocatesTheRawOrigin) {
  SurveyRegistration registration{.profile = {SurveyAxisOrder::XyzYUp, 0.5}, .origin = {100, 200, 300},
      .projectFromRebasedMetres = MakeSurveyPose({4, 5, 6}, {90, 90, 90})};
  ASSERT_TRUE(IsRigidSiteTransform(registration.projectFromRebasedMetres));
  EXPECT_EQ(SurveyProjectPoint(registration, registration.origin), (SitePoint{4, 5, 6}));
  EXPECT_EQ(SurveyProjectPoint(registration, {102, 204, 306}), (SitePoint{7, 7, 5}));
  registration.projectFromRebasedMetres = MakeSurveyPose({}, {});
  registration.projectFromRebasedMetres[0] = -1.0;
  EXPECT_THROW((void)SurveyProjectPoint(registration, registration.origin), std::invalid_argument);
  registration.projectFromRebasedMetres[0] = 2.0;
  EXPECT_THROW((void)SurveyProjectPoint(registration, registration.origin), std::invalid_argument);
}

TEST(SurveyRegistration, RecoversLargeOffsetRigidFitAndKeepsHeldOutStatisticsSeparate) {
  SurveyRegistration registration{.profile = {SurveyAxisOrder::EastingNorthingHeight, 0.001},
      .origin = {450'000'000, 5'410'000'000, 25'000}};
  SurveyCloud cloud;
  const std::array offsets{SitePoint{0, 0, 0}, SitePoint{1200, 250, 0}, SitePoint{-500, 2800, 150},
      SitePoint{600, -400, 1300}, SitePoint{750, -525, 175}, SitePoint{-900, 1230, 500}};
  for (size_t i = 0; i < offsets.size(); ++i) {
    const auto [easting, northing, height] = offsets[i];
    cloud.samples.push_back({{registration.origin[0] + easting, registration.origin[1] + northing,
                             registration.origin[2] + height}});
    const SitePoint target{4.0 - northing * 0.001, -2.0 + easting * 0.001, 8.0 + height * 0.001};
    registration.landmarks.push_back({static_cast<uint32_t>(i), target, i >= 4});
  }
  auto fit = FitSurveyLandmarks(cloud, registration);
  ASSERT_TRUE(IsRigidSiteTransform(fit.projectFromRebasedMetres));
  ASSERT_TRUE(fit.fitRmsMetres && fit.checkRmsMetres);
  EXPECT_LT(*fit.fitRmsMetres, 1e-12);
  EXPECT_LT(*fit.checkRmsMetres, 1e-12);
  registration.projectFromRebasedMetres = fit.projectFromRebasedMetres;
  ExpectPointNear(SurveyProjectPoint(registration, cloud.samples[0].xyz), {4, -2, 8});
  ExpectPointNear(SurveyProjectPoint(registration, cloud.samples[4].xyz), registration.landmarks[4].projectMetres);

  registration.landmarks[4].projectMetres[0] += 0.3;
  registration.landmarks[4].projectMetres[1] -= 0.4;
  registration.landmarks[5].projectMetres[2] -= 0.1;
  const auto withDisplacedChecks = FitSurveyLandmarks(cloud, registration);
  EXPECT_EQ(withDisplacedChecks.projectFromRebasedMetres, fit.projectFromRebasedMetres);
  const auto reported = EvaluateSurveyLandmarks(cloud, registration);
  ASSERT_TRUE(reported.fitRmsMetres && reported.checkRmsMetres);
  EXPECT_LT(*reported.fitRmsMetres, 1e-12);
  EXPECT_NEAR(*reported.checkRmsMetres, std::sqrt((0.25 + 0.01) / 2.0), 1e-12);
  EXPECT_NEAR(reported.maximumMetres, 0.5, 1e-12);
  ASSERT_EQ(reported.residuals.size(), offsets.size());
  ExpectPointNear(reported.residuals[4].deltaMetres, {-0.3, 0.4, 0.0});
  ExpectPointNear(reported.residuals[5].deltaMetres, {0.0, 0.0, 0.1});
}

TEST(SurveyRegistration, SolvesPlanarThreePointHalfTurn) {
  const SurveyCloud cloud{.samples = {{{0, 0, 0}}, {{2, 0, 0}}, {{0, 0, 4}}}};
  SurveyRegistration registration{.profile = {SurveyAxisOrder::XyzYUp, 1},
      .landmarks = {{0, {1, 2, 3}}, {1, {-1, 2, 3}}, {2, {1, 2, -1}}}};
  const auto fit = FitSurveyLandmarks(cloud, registration);
  ASSERT_TRUE(IsRigidSiteTransform(fit.projectFromRebasedMetres));
  ASSERT_TRUE(fit.fitRmsMetres);
  EXPECT_LT(*fit.fitRmsMetres, 1e-12);
  EXPECT_FALSE(fit.checkRmsMetres);
  registration.projectFromRebasedMetres = fit.projectFromRebasedMetres;
  ExpectPointNear(SurveyProjectPoint(registration, {3, 1, 2}), {-2, 3, 1});
}

TEST(SurveyRegistration, ReportsABadCorrespondenceWithoutSilentlyDiscardingIt) {
  const SurveyCloud cloud{.samples = {{{0, 0, 0}}, {{2, 0, 0}}, {{-2, 0, 0}}, {{0, 0, 3}},
      {{0, 0, -3}}, {{0, 2, 0}}, {{0, -2, 0}}, {{5, 3, 1}}}};
  SurveyRegistration registration{.profile = {SurveyAxisOrder::XyzYUp, 1}};
  for (size_t i = 0; i < cloud.samples.size(); ++i)
    registration.landmarks.push_back({static_cast<uint32_t>(i), cloud.samples[i].xyz, i == 7});
  registration.landmarks[0].projectMetres[0] = 7;
  const auto result = FitSurveyLandmarks(cloud, registration);
  ASSERT_TRUE(result.fitRmsMetres && result.checkRmsMetres);
  EXPECT_NEAR(*result.fitRmsMetres, std::sqrt(6.0), 1e-12);
  EXPECT_NEAR(*result.checkRmsMetres, 1.0, 1e-12);
  EXPECT_NEAR(result.maximumMetres, 6.0, 1e-12);
  ExpectPointNear(result.residuals[0].deltaMetres, {-6, 0, 0});
}

TEST(SurveyRegistration, RejectsCollinearityInEitherFrameAndAmbiguousCorrespondences) {
  SurveyCloud cloud{.samples = {{{0, 0, 0}}, {{1, 0, 0}}, {{0, 1, 0}}, {{1, 1, 0}}}};
  SurveyRegistration registration{.profile = {SurveyAxisOrder::XyzYUp, 1},
      .landmarks = {{0, {0, 0, 0}}, {1, {1, 1, 0}}, {2, {0, 1, 0}}, {3, {1, 0, 0}}}};
  EXPECT_THROW((void)FitSurveyLandmarks(cloud, registration), std::invalid_argument);
  registration.landmarks.pop_back();
  registration.landmarks[2].projectMetres = {2, 2, 0};
  EXPECT_THROW((void)FitSurveyLandmarks(cloud, registration), std::invalid_argument);
  registration.landmarks[2].projectMetres = {0, 1, 0};
  cloud.samples[2].xyz = {2, 0, 0};
  EXPECT_THROW((void)FitSurveyLandmarks(cloud, registration), std::invalid_argument);
  cloud.samples[2].xyz = {0, 1, 0};
  registration.landmarks[2].checkOnly = true;
  EXPECT_THROW((void)FitSurveyLandmarks(cloud, registration), std::invalid_argument);
}

TEST(SurveyRegistration, RejectsInvalidUnitsCoordinatesAndLandmarkIndices) {
  constexpr double infinity = std::numeric_limits<double>::infinity();
  EXPECT_THROW(ValidateSurveyProfile({SurveyAxisOrder::XyzYUp, 0.0}), std::invalid_argument);
  EXPECT_THROW(ValidateSurveyProfile({SurveyAxisOrder::XyzYUp, infinity}), std::invalid_argument);
  EXPECT_THROW(ValidateSurveyProfile({static_cast<SurveyAxisOrder>(-1), 1.0}), std::invalid_argument);
  EXPECT_THROW((void)MakeSurveyPose({}, {0.0, infinity, 0.0}), std::invalid_argument);
  EXPECT_THROW((void)RebasedSurveyMetres({}, {}, {0.0, infinity, 0.0}), std::invalid_argument);
  SurveyRegistration registration{.projectFromRebasedMetres = MakeSurveyPose({}, {}),
      .landmarks = {{1, {0, 0, 0}}}};
  EXPECT_THROW((void)EvaluateSurveyLandmarks(SurveyCloud{.samples = {{{0, 0, 0}}}}, registration), std::invalid_argument);
  registration.landmarks.clear();
  const auto empty = EvaluateSurveyLandmarks({}, registration);
  EXPECT_FALSE(empty.fitRmsMetres || empty.checkRmsMetres);
  EXPECT_TRUE(empty.residuals.empty());
}

TEST(SurveyRegistration, PreviewSelectsOrderedSourceIndicesWithoutModifyingMeasurements) {
  const std::vector<SurveySample> original{{{13, 14, 15}, std::array<uint8_t, 3>{1, 2, 3}},
      {{23, 24, 25}}, {{33, 34, 35}}, {{43, 44, 45}}, {{53, 54, 55}}};
  SurveyCloud cloud{.samples = original};
  EXPECT_EQ(SurveyDisplayIndices(cloud.samples.size(), 3), (std::vector<uint32_t>{0, 2, 4}));
  EXPECT_EQ(SurveyDisplayIndices(cloud.samples.size(), 1), (std::vector<uint32_t>{0}));
  EXPECT_TRUE(SurveyDisplayIndices(cloud.samples.size(), 0).empty());
  EXPECT_EQ(SurveyDisplayIndices(cloud.samples.size()), (std::vector<uint32_t>{0, 1, 2, 3, 4}));
  EXPECT_EQ(cloud.samples, original);
  const auto retained = SurveyDisplayIndices(kMaxSurveySamples);
  ASSERT_EQ(retained.size(), kMaxSurveyDisplaySamples);
  EXPECT_EQ(retained.front(), 0u);
  EXPECT_EQ(retained.back(), kMaxSurveySamples - 1);
  EXPECT_TRUE(std::ranges::is_sorted(retained));
  EXPECT_EQ(std::ranges::adjacent_find(retained), retained.end());
}

} // namespace
} // namespace container::util

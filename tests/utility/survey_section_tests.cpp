#include "Container/utility/SurveySection.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace container::util {
namespace {

using geometry::TerrainSectionSegment;

const SiteFrame kSiteFrame{"EPSG:25832", "Local survey datum", {550000, 6700000, 120}, 0};

SiteSection Section(double length = 8.0, double halfWidth = 0.5) {
  const auto origin = kSiteFrame.originMetres;
  return {.terrainLayerKey = "terrain", .startEastNorthMetres = {origin[0], origin[1]},
      .endEastNorthMetres = {origin[0] + length, origin[1]}, .surveyHalfWidthMetres = halfWidth};
}

std::shared_ptr<SurveyCloud> Cloud(std::initializer_list<SitePoint> positions = {}) {
  auto cloud = std::make_shared<SurveyCloud>();
  cloud->path = "measured.xyz";
  cloud->fingerprint = {std::string(64, 'a'), 128};
  for (const auto& xyz : positions) cloud->samples.push_back({xyz, {}});
  return cloud;
}

SurveyRegistration Registration(const SurveyCloud& cloud) {
  const auto origin = cloud.samples.front().xyz;
  return {.surveyPath = cloud.path, .surveyFingerprint = cloud.fingerprint,
      .profile = {SurveyAxisOrder::XyzYUp, 1.0}, .origin = origin,
      .projectFromRebasedMetres = MakeSurveyPose(origin, {}), .method = SurveyRegistrationMethod::Manual};
}

TEST(SurveySection, ClosedCorridorAndAnalyticTerrainProfileKeepGaps) {
  const auto cloud = Cloud({{0, 12, 0}, {1, 13, -0.5}, {1, 9, 0.5}, {2, 6, 0.50001},
      {-0.0001, 10, 0}, {4, 17, 0}, {8, 18, 0}, {8.0001, 3, 0}});
  // Project Y follows an independent analytic line from station 0 to 2 and
  // from 6 to 8. The profile deliberately has no valid data in between.
  const std::array terrain{TerrainSectionSegment{0, 2, 10, 12}, TerrainSectionSegment{6, 8, 15, 16}};
  const auto result = BuildSurveySection(cloud, Registration(*cloud), {}, kSiteFrame, Section(), terrain, true);
  ASSERT_EQ(result.observations.size(), 5u);
  const auto& rows = result.observations;
  EXPECT_EQ(result.startProjectMetres, (SitePoint{0, 0, 0}));
  EXPECT_EQ(result.endProjectMetres, (SitePoint{8, 0, 0}));
  EXPECT_EQ(result.lengthMetres, 8.0);
  EXPECT_EQ(result.halfWidthMetres, 0.5);
  EXPECT_EQ(rows[0].sampleIndex, 0u);
  EXPECT_EQ(rows[0].stationMetres, 0.0);
  EXPECT_EQ(rows[1].sampleIndex, 1u);
  EXPECT_EQ(rows[1].stationMetres, 1.0);
  EXPECT_EQ(rows[1].lateralOffsetMetres, 0.5);
  EXPECT_EQ(rows[1].elevationMetres, 133.0);
  EXPECT_EQ(rows[1].terrainElevationMetres, 131.0);
  EXPECT_EQ(rows[1].terrainResidualMetres, 2.0);
  EXPECT_EQ(rows[2].sampleIndex, 2u);
  EXPECT_EQ(rows[2].lateralOffsetMetres, -0.5);
  EXPECT_EQ(rows[2].terrainResidualMetres, -2.0);
  EXPECT_EQ(rows[3].sampleIndex, 5u);
  EXPECT_EQ(rows[3].stationMetres, 4.0);
  EXPECT_FALSE(rows[3].terrainElevationMetres);
  EXPECT_FALSE(rows[3].terrainResidualMetres);
  EXPECT_EQ(rows[4].sampleIndex, 6u);
  EXPECT_EQ(rows[4].stationMetres, 8.0);
  EXPECT_EQ(rows[4].terrainElevationMetres, 136.0);
  EXPECT_EQ(rows[4].terrainResidualMetres, 2.0);
  ASSERT_EQ(result.stationCounts.size(), 32u);
  EXPECT_EQ(result.stationCounts[4], 2u);
  EXPECT_EQ(result.stationCounts[8], 0u);
  EXPECT_EQ(result.stationCounts[16], 1u);
  EXPECT_EQ(result.stationCounts.back(), 1u);
  EXPECT_EQ(std::accumulate(result.stationCounts.begin(), result.stationCounts.end(), 0u), 5u);
}

TEST(SurveySection, RotatedSiteFrameAndReversePreserveSurveyAndFlipLateralSign) {
  const auto cloud = Cloud({{0, 3, 0}, {0.5, 3, 1}, {-0.5, 4, 2}, {0, 5, 8},
      {std::nextafter(0.5, 1.0), 4, 2}});
  auto frame = kSiteFrame;
  frame.projectXAngleDegrees = 90;
  auto section = Section();
  const auto forward = BuildSurveySection(cloud, Registration(*cloud), {}, frame, section, {}, false);
  ASSERT_EQ(forward.observations.size(), 4u);
  EXPECT_EQ(forward.endProjectMetres, (SitePoint{0, 0, 8}));
  EXPECT_EQ(forward.observations[1].stationMetres, 1.0);
  EXPECT_EQ(forward.observations[1].lateralOffsetMetres, 0.5);
  EXPECT_EQ(forward.observations[2].lateralOffsetMetres, -0.5);

  std::swap(section.startEastNorthMetres, section.endEastNorthMetres);
  const auto reverse = BuildSurveySection(cloud, Registration(*cloud), {}, frame, section, {}, false);
  ASSERT_EQ(reverse.observations.size(), 4u);
  EXPECT_EQ(reverse.observations[0].stationMetres, 8.0);
  EXPECT_EQ(reverse.observations[1].stationMetres, 7.0);
  EXPECT_EQ(reverse.observations[1].lateralOffsetMetres, -0.5);
  EXPECT_EQ(reverse.observations[2].lateralOffsetMetres, 0.5);
  EXPECT_EQ(reverse.observations[3].stationMetres, 0.0);
}

TEST(SurveySection, ClosedObliqueCorridorUsesPlanarDistanceAndKeepsCentrelineEndpoints) {
  const auto cloud = Cloud({{0, 4, 0}, {4, 5, -3}, {7, 5, 1}, {1.5, 5, 2}, {3, 5, 4},
      {7.04, 8, 0.97}, {-3.03, 5, -4.04}});
  auto section = Section(3.0, 5.0);
  section.endEastNorthMetres[1] -= 4;
  const auto oblique = BuildSurveySection(cloud, Registration(*cloud), {}, kSiteFrame, section, {}, false);
  ASSERT_EQ(oblique.observations.size(), 5u);
  EXPECT_EQ(oblique.lengthMetres, 5.0);
  EXPECT_EQ(oblique.observations[1].stationMetres, 0.0);
  EXPECT_EQ(oblique.observations[1].lateralOffsetMetres, 5.0);
  EXPECT_EQ(oblique.observations[2].stationMetres, 5.0);
  EXPECT_EQ(oblique.observations[2].lateralOffsetMetres, 5.0);

  section.surveyHalfWidthMetres = 0;
  const auto centreline = BuildSurveySection(cloud, Registration(*cloud), {}, kSiteFrame, section, {}, false);
  ASSERT_EQ(centreline.observations.size(), 3u);
  EXPECT_EQ(centreline.observations.front().stationMetres, 0.0);
  EXPECT_EQ(centreline.observations[1].stationMetres, 2.5);
  EXPECT_EQ(centreline.observations.back().stationMetres, 5.0);
}

TEST(SurveySection, RawSurveyAndIfcEvidenceUseOriginalSampleIndexAndSeparateResidual) {
  const auto cloud = Cloud({{605000000, 6850000000, 210000}, {605001000, 6850000250, 210500}});
  cloud->samples[1].rgb = std::array<uint8_t, 3>{100, 150, 220};
  auto registration = Registration(*cloud);
  registration.profile = {SurveyAxisOrder::EastingNorthingHeight, 0.001};
  registration.projectFromRebasedMetres = MakeSurveyPose({0, 10, 0}, {});
  auto deviation = std::make_shared<SurveyDeviationResult>();
  deviation->elements = {{{"project-a:#18", "id-18", "Design wall"}},
      {{"project-a:#35", "id-35", "Secondary wall"}}};
  deviation->samples = {{{0, 10, 0}}, {{1, 10.5, -0.25}, SurveySurfaceMatch{0, {1, 10.5, 0}, 0.25},
      SurveySurfaceMatch{1, {1, 10.5, -0.515}, 0.265}}};
  const std::array terrain{TerrainSectionSegment{0.0, 8.0, 9.0, 9.0}};
  const auto result = BuildSurveySection(cloud, registration, deviation, kSiteFrame, Section(), terrain, true);
  EXPECT_EQ(result.cloud, cloud);
  EXPECT_EQ(result.deviation, deviation);
  EXPECT_EQ(result.registration, registration);
  ASSERT_EQ(result.observations.size(), 2u);
  const auto& row = result.observations[1];
  EXPECT_EQ(row.sampleIndex, 1u);
  EXPECT_EQ(result.cloud->samples[row.sampleIndex], cloud->samples[1]);
  EXPECT_EQ(row.projectMetres, (SitePoint{1, 10.5, -0.25}));
  EXPECT_EQ(row.stationMetres, 1.0);
  EXPECT_EQ(row.lateralOffsetMetres, 0.25);
  EXPECT_EQ(row.elevationMetres, 130.5);
  EXPECT_EQ(row.terrainElevationMetres, 129.0);
  EXPECT_EQ(row.terrainResidualMetres, 1.5);
  const auto& evidence = result.deviation->samples[row.sampleIndex];
  ASSERT_TRUE(evidence.match && evidence.competingMatch);
  EXPECT_EQ(evidence.match->surfaceMetres, (SitePoint{1, 10.5, 0}));
  EXPECT_EQ(evidence.match->distanceMetres, 0.25);
  EXPECT_EQ(result.deviation->elements[evidence.match->occurrenceIndex].occurrence.id, "project-a:#18");
  EXPECT_EQ(result.deviation->elements[evidence.competingMatch->occurrenceIndex].occurrence.id, "project-a:#35");
}

TEST(SurveySection, UnqualifiedReferenceSuppressesResidualAndLargeDatumRetainsSmallPreciseOffset) {
  const auto cloud = Cloud({{1, 0.03125, 0}});
  const auto registration = Registration(*cloud);
  auto frame = kSiteFrame;
  frame.originMetres[2] = 1e15;
  const std::array terrain{TerrainSectionSegment{0, 8, 0, 0}};
  const auto unresolved = BuildSurveySection(cloud, registration, {}, frame, Section(), terrain, false);
  ASSERT_EQ(unresolved.observations.size(), 1u);
  EXPECT_FALSE(unresolved.terrainResidualQualified);
  EXPECT_FALSE(unresolved.observations[0].terrainElevationMetres);
  EXPECT_FALSE(unresolved.observations[0].terrainResidualMetres);
  const auto qualified = BuildSurveySection(cloud, registration, {}, frame, Section(), terrain, true);
  ASSERT_EQ(qualified.observations.size(), 1u);
  EXPECT_TRUE(qualified.terrainResidualQualified);
  EXPECT_EQ(qualified.observations[0].elevationMetres, 1e15);
  EXPECT_EQ(qualified.observations[0].terrainElevationMetres, 1e15);
  EXPECT_EQ(qualified.observations[0].terrainResidualMetres, 0.03125);
}

TEST(SurveySection, PlotLimitPreservesEveryExactRowAndCountsEvidenceBeforeSampling) {
  const size_t count = kMaxSurveySectionPlotPoints + 123;
  const auto cloud = Cloud();
  for (size_t index = 0; index < count; ++index)
    cloud->samples.push_back({{100.0 * static_cast<double>(index) / static_cast<double>(count - 1), 0, 0}, {}});
  const auto result = BuildSurveySection(cloud, Registration(*cloud), {}, kSiteFrame, Section(100), {}, false);
  ASSERT_EQ(result.observations.size(), count);
  ASSERT_EQ(result.plotObservationIndices.size(), kMaxSurveySectionPlotPoints);
  EXPECT_EQ(result.plotObservationIndices.front(), 0u);
  EXPECT_EQ(result.plotObservationIndices.back(), count - 1);
  EXPECT_TRUE(std::ranges::is_sorted(result.plotObservationIndices));
  EXPECT_EQ(result.observations[100].sampleIndex, 100u);
  EXPECT_EQ(result.stationCounts.size(), kMaxSurveySectionStationBins);
  EXPECT_EQ(std::accumulate(result.stationCounts.begin(), result.stationCounts.end(), 0u), count);

  const auto skipped = std::ranges::adjacent_find(result.plotObservationIndices,
      [](uint32_t before, uint32_t after) { return after > before + 1; });
  ASSERT_NE(skipped, result.plotObservationIndices.end());
  const uint32_t sparseMatchIndex = *skipped + 1;
  auto deviation = std::make_shared<SurveyDeviationResult>();
  deviation->elements.push_back({{"ifc:#35", "id-35", "Sparse wall"}});
  for (const auto& sample : cloud->samples) deviation->samples.push_back({.projectMetres = sample.xyz});
  deviation->samples[sparseMatchIndex].match = SurveySurfaceMatch{0, cloud->samples[sparseMatchIndex].xyz, 0};
  const auto withDeviation = BuildSurveySection(cloud, Registration(*cloud), deviation, kSiteFrame, Section(100), {}, false);
  EXPECT_EQ(withDeviation.plotObservationIndices, result.plotObservationIndices);
  EXPECT_EQ(withDeviation.plotDeviationObservationIndices, (std::vector<uint32_t>{sparseMatchIndex}));
  EXPECT_EQ(withDeviation.stationCounts, result.stationCounts);
}

TEST(SurveySection, RejectsUnacceptedOrStaleEvidenceAndHonoursCancellation) {
  const auto cloud = Cloud({{1, 2, 0}});
  auto registration = Registration(*cloud);
  const auto section = Section();
  auto wrongPose = std::make_shared<SurveyDeviationResult>();
  wrongPose->samples = {{{1, 3, 0}}};
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, wrongPose, kSiteFrame, section, {}, false),
      std::invalid_argument);

  const std::array reversedTerrain{TerrainSectionSegment{4, 8, 0, 0}, TerrainSectionSegment{0, 1, 0, 0}};
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, {}, kSiteFrame, section, reversedTerrain, true),
      std::invalid_argument);
  auto invalidSection = section;
  invalidSection.surveyHalfWidthMetres = -1;
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, {}, kSiteFrame, invalidSection, {}, false),
      std::invalid_argument);
  invalidSection = section;
  invalidSection.endEastNorthMetres = invalidSection.startEastNorthMetres;
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, {}, kSiteFrame, invalidSection, {}, false),
      std::invalid_argument);

  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, {}, kSiteFrame, section, {}, false, stop.get_token()),
      ModelImportCancelled);
  registration.method = SurveyRegistrationMethod::Unregistered;
  EXPECT_THROW((void)BuildSurveySection(cloud, registration, {}, kSiteFrame, section, {}, false),
      std::invalid_argument);
}

} // namespace
} // namespace container::util

#include "Container/utility/SiteSectionGeology.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <memory>
#include <stop_token>

namespace container::util {
namespace {

constexpr double kEasting = 450'000.0, kNorthing = 5'410'000.0;
constexpr double kTolerance = 1e-8;

const SiteFrame kFrame{"EPSG:25832", "EPSG:5783", {kEasting, kNorthing, 27.0}, 25.0};

SiteSection Section(double halfWidth) {
  return {.startEastNorthMetres = {kEasting, kNorthing},
      .endEastNorthMetres = {kEasting + 10.0, kNorthing}, .geologyHalfWidthMetres = halfWidth};
}

SitePoint At(double easting, double northing, double height) {
  return {kEasting + easting, kNorthing + northing, height};
}

std::shared_ptr<SiteGeologyData> Source() {
  auto source = std::make_shared<SiteGeologyData>();
  source->horizontalReference = kFrame.horizontalReference;
  source->verticalReference = kFrame.verticalReference;
  return source;
}

const SiteSectionGeologyDataset& OnlyDataset(const SiteSectionGeologyResult& result) {
  EXPECT_EQ(result.datasets.size(), 1u);
  return result.datasets.at(0);
}

void ExpectInterval(const SiteSectionGeologyInterval& interval, std::optional<size_t> sourceIndex,
                    double fromDepth, double toDepth, double fromHeight, double toHeight) {
  EXPECT_EQ(interval.intervalIndex, sourceIndex);
  EXPECT_NEAR(interval.fromDepthMetres, fromDepth, kTolerance);
  EXPECT_NEAR(interval.toDepthMetres, toDepth, kTolerance);
  EXPECT_NEAR(interval.fromElevationMetres, fromHeight, kTolerance);
  EXPECT_NEAR(interval.toElevationMetres, toHeight, kTolerance);
}

void ExpectTrace(const SiteSectionGeologySegment& line, double from, double to,
                 double fromHeight, double toHeight) {
  EXPECT_NEAR(line.fromStationMetres, from, kTolerance);
  EXPECT_NEAR(line.toStationMetres, to, kTolerance);
  EXPECT_NEAR(line.fromElevationMetres, fromHeight, kTolerance);
  EXPECT_NEAR(line.toElevationMetres, toHeight, kTolerance);
}

TEST(SiteSectionGeology, KeepsBoreholeElevationsGapsAndOffsetsAsIndependentEvidence) {
  auto source = Source();
  source->boreholes = {
      {.id = "BH-A", .collarMetres = At(2.0, 0.5, 122.5), .vertical = true, .totalDepthMetres = 8.0,
       .loggedDepthMetres = 8.0, .source = {.reference = "Log A"},
       .intervals = {{1, 1.0, 3.0, "Gravel"}, {2, 4.0, 6.0, "Shale"}}},
      {.id = "BH-B", .collarMetres = At(10.0, -1.0, 121.25), .vertical = true, .loggedDepthMetres = 2.5,
       .intervals = {{1, 0.0, 2.5, "Sandstone"}}},
      {.id = "BH-C", .collarMetres = At(6.0, 0.0, 120.0), .vertical = false, .loggedDepthMetres = 5.0,
       .intervals = {{1, 0.0, 5.0, "Clay"}}},
      {.id = "Beyond B", .collarMetres = At(10.01, 0.0, 120.0), .vertical = true},
      {.id = "Outside width", .collarMetres = At(5.0, 1.01, 120.0), .vertical = true}};
  const std::array inputs{SiteSectionGeologyInput{"local-logs", source, std::nullopt}};
  const auto section = Section(1.0);
  const auto result = BuildSiteSectionGeology(kFrame, section, inputs);
  const auto& dataset = OnlyDataset(result);
  ASSERT_EQ(dataset.boreholes.size(), 2u);
  EXPECT_EQ(dataset.input.source.get(), source.get());
  EXPECT_EQ(dataset.input.layerKey, "local-logs");
  EXPECT_TRUE(dataset.surfaces.empty());

  const auto& a = dataset.boreholes[0];
  EXPECT_EQ(a.boreholeIndex, 0u);
  EXPECT_NEAR(a.stationMetres, 2.0, kTolerance);
  EXPECT_NEAR(a.lateralOffsetMetres, 0.5, kTolerance);
  EXPECT_NEAR(a.collarElevationMetres, 122.5, kTolerance);
  ASSERT_EQ(a.intervals.size(), 5u);
  ExpectInterval(a.intervals[0], std::nullopt, 0, 1, 122.5, 121.5);
  ExpectInterval(a.intervals[1], 0u, 1, 3, 121.5, 119.5);
  ExpectInterval(a.intervals[2], std::nullopt, 3, 4, 119.5, 118.5);
  ExpectInterval(a.intervals[3], 1u, 4, 6, 118.5, 116.5);
  ExpectInterval(a.intervals[4], std::nullopt, 6, 8, 116.5, 114.5);

  const auto& b = dataset.boreholes[1];
  EXPECT_EQ(b.boreholeIndex, 1u);
  EXPECT_NEAR(b.stationMetres, 10.0, kTolerance);
  EXPECT_NEAR(b.lateralOffsetMetres, -1.0, kTolerance);
  ASSERT_EQ(b.intervals.size(), 1u);
  ExpectInterval(b.intervals[0], 0u, 0.0, 2.5, 121.25, 118.75);

  const auto narrow = BuildSiteSectionGeology(kFrame, Section(0.5), inputs);
  const auto& one = OnlyDataset(narrow);
  ASSERT_EQ(one.boreholes.size(), 1u);
  EXPECT_EQ(one.boreholes[0].boreholeIndex, a.boreholeIndex);
  ASSERT_EQ(one.boreholes[0].intervals.size(), a.intervals.size());
  ExpectInterval(one.boreholes[0].intervals[2], std::nullopt, 3, 4, 119.5, 118.5);
  EXPECT_TRUE(one.surfaces.empty());

  auto reversed = section;
  std::swap(reversed.startEastNorthMetres, reversed.endEastNorthMetres);
  const auto reversedResult = BuildSiteSectionGeology(kFrame, reversed, inputs);
  const auto& reverseLogs = OnlyDataset(reversedResult).boreholes;
  ASSERT_EQ(reverseLogs.size(), 2u);
  EXPECT_EQ(reverseLogs[0].boreholeIndex, 1u);
  EXPECT_NEAR(reverseLogs[0].stationMetres, 0.0, kTolerance);
  EXPECT_NEAR(reverseLogs[0].lateralOffsetMetres, 1.0, kTolerance);
  EXPECT_NEAR(reverseLogs[1].stationMetres, 8.0, kTolerance);
  EXPECT_NEAR(reverseLogs[1].lateralOffsetMetres, -0.5, kTolerance);
}

TEST(SiteSectionGeology, ClipsSuppliedTriangleIntersectionsWithoutUsingTheBoreholeCorridor) {
  auto source = Source();
  source->surfaces = {
      {.id = "Bedrock", .name = "Independent interpretation", .source = {.reference = "External model B",
          .scaleDenominator = 200.0, .verticalUncertaintyMetres = 0.25},
       .verticesMetres = {At(-4, -1, 20), At(14, -1, 38), At(14, 1, 38), At(-4, 1, 20)},
       .triangles = {{0, 1, 2}, {0, 2, 3}}},
      {.id = "Near the section", .verticesMetres = {At(1, 0.1, 39), At(9, 0.2, 39), At(4, 1, 39)},
       .triangles = {{0, 1, 2}}}};
  const std::array inputs{SiteSectionGeologyInput{"interpreted", source, std::nullopt}};
  for (const double width : {0.0, 3.0}) {
    const auto result = BuildSiteSectionGeology(kFrame, Section(width), inputs);
    const auto& dataset = OnlyDataset(result);
    ASSERT_EQ(dataset.surfaces.size(), 1u);
    const auto& trace = dataset.surfaces[0];
    EXPECT_EQ(trace.surfaceIndex, 0u);
    EXPECT_EQ(dataset.input.source->surfaces[trace.surfaceIndex].source.reference, "External model B");
    ASSERT_EQ(trace.segments.size(), 2u);
    ExpectTrace(trace.segments[0], 0, 5, 24, 29);
    ExpectTrace(trace.segments[1], 5, 10, 29, 34);
    EXPECT_EQ(trace.segments[0].triangleIndex, 1u);
    EXPECT_EQ(trace.segments[1].triangleIndex, 0u);
  }

  auto reversed = Section(0.0);
  std::swap(reversed.startEastNorthMetres, reversed.endEastNorthMetres);
  const auto reverse = BuildSiteSectionGeology(kFrame, reversed, inputs);
  const auto& segments = OnlyDataset(reverse).surfaces.at(0).segments;
  ASSERT_EQ(segments.size(), 2u);
  ExpectTrace(segments[0], 0, 5, 34, 29);
  ExpectTrace(segments[1], 5, 10, 29, 24);
}

TEST(SiteSectionGeology, KeepsOnlyCoplanarOutlinesAndShowsOneSharedEdge) {
  auto source = Source();
  source->surfaces = {
      {.id = "Vertical patch", .verticesMetres = {At(2, 0, 94), At(4, 0, 94), At(4, 0, 96), At(2, 0, 96)},
       .triangles = {{0, 1, 2}, {0, 2, 3}, {2, 1, 0}}},
      {.id = "Shared edge", .verticesMetres = {At(5, 0, 100), At(7, 0, 100), At(6, 1, 105), At(6, -1, 98)},
       .triangles = {{0, 1, 2}, {1, 0, 3}}},
      {.id = "Tangent only", .verticesMetres = {At(5, 0, 100), At(6, 1, 99), At(5, 2, 99)},
       .triangles = {{0, 1, 2}}}};
  const std::array inputs{SiteSectionGeologyInput{"interpreted", source, std::nullopt}};
  const auto result = BuildSiteSectionGeology(kFrame, Section(1.0), inputs);
  const auto& surfaces = OnlyDataset(result).surfaces;
  ASSERT_EQ(surfaces.size(), 2u);
  const auto& outline = surfaces[0].segments;
  ASSERT_EQ(outline.size(), 4u);
  ExpectTrace(outline[0], 2, 2, 94, 96);
  ExpectTrace(outline[1], 2, 4, 94, 94);
  ExpectTrace(outline[2], 2, 4, 96, 96);
  ExpectTrace(outline[3], 4, 4, 94, 96);
  ASSERT_EQ(surfaces[1].segments.size(), 1u);
  ExpectTrace(surfaces[1].segments[0], 5, 7, 100, 100);
  EXPECT_EQ(surfaces[1].segments[0].triangleIndex, 0u);
}

TEST(SiteSectionGeology, LeavesSeparateSuppliedPatchesDisconnected) {
  auto source = Source();
  source->surfaces = {
      {.id = "Disconnected TIN", .verticesMetres = {At(0, 0, 80), At(3, 0, 83), At(2, 1, 80),
                                                    At(7, 0, 95), At(10, 0, 96), At(8, -1, 90)},
       .triangles = {{0, 1, 2}, {3, 4, 5}}}};
  const std::array inputs{SiteSectionGeologyInput{"interpreted", source, std::nullopt}};
  const auto result = BuildSiteSectionGeology(kFrame, Section(100.0), inputs);
  const auto& segments = OnlyDataset(result).surfaces.at(0).segments;
  ASSERT_EQ(segments.size(), 2u);
  ExpectTrace(segments[0], 0, 3, 80, 83);
  ExpectTrace(segments[1], 7, 10, 95, 96);
}

TEST(SiteSectionGeology, QualifiesIndependentSourceDatumsBeforeDrawing) {
  auto known = Source();
  known->verticalReference = "Drilling local datum";
  known->boreholes = {{.id = "BH", .collarMetres = At(1, 0, 90), .vertical = true, .loggedDepthMetres = 3,
      .intervals = {{1, 0.0, 3.0, "Clay"}}}};
  known->surfaces = {{.id = "TIN", .verticesMetres = {At(0, 0, 80), At(2, 0, 80), At(1, 1, 90)},
      .triangles = {{0, 1, 2}}}};
  auto unknown = std::make_shared<SiteGeologyData>(*known);
  unknown->verticalReference.clear();
  auto wrongProjection = std::make_shared<SiteGeologyData>(*known);
  wrongProjection->horizontalReference = "EPSG:32631";
  const SiteVerticalConversion offset{2.5, "Checked collar benchmark"};
  const std::array inputs{SiteSectionGeologyInput{"unqualified", known, std::nullopt},
      SiteSectionGeologyInput{"converted", known, offset},
      SiteSectionGeologyInput{"unknown", unknown, offset},
      SiteSectionGeologyInput{"wrong-projection", wrongProjection, offset}};
  const auto result = BuildSiteSectionGeology(kFrame, Section(0.0), inputs);
  ASSERT_EQ(result.datasets.size(), 4u);
  for (size_t index : {0u, 2u, 3u}) {
    EXPECT_FALSE(result.datasets[index].diagnostic.empty());
    EXPECT_TRUE(result.datasets[index].boreholes.empty());
    EXPECT_TRUE(result.datasets[index].surfaces.empty());
  }
  const auto& converted = result.datasets[1];
  EXPECT_TRUE(converted.diagnostic.empty());
  EXPECT_EQ(converted.input.heightConversion, offset);
  ASSERT_EQ(converted.boreholes.size(), 1u);
  const auto& log = converted.boreholes[0];
  EXPECT_NEAR(log.collarElevationMetres, 92.5, kTolerance);
  ASSERT_EQ(log.intervals.size(), 1u);
  ExpectInterval(log.intervals[0], 0u, 0, 3, 92.5, 89.5);
  ASSERT_EQ(converted.surfaces.size(), 1u);
  ExpectTrace(converted.surfaces[0].segments.at(0), 0, 2, 82.5, 82.5);
}

TEST(SiteSectionGeology, ProjectsObliqueCorridorsAtProjectedCoordinatesAndCanBeCancelled) {
  auto source = Source();
  // Along direction (3, 4) by 5 m, then 1 m to the left (-0.8, 0.6).
  source->boreholes = {{.id = "Oblique", .collarMetres = At(2.2, 4.6, 12), .vertical = true}};
  const std::array inputs{SiteSectionGeologyInput{"oblique", source, std::nullopt}};
  auto section = Section(1.0);
  section.endEastNorthMetres = {kEasting + 6.0, kNorthing + 8.0};
  const auto result = BuildSiteSectionGeology(kFrame, section, inputs);
  EXPECT_NEAR(result.lengthMetres, 10.0, kTolerance);
  const auto& boreholes = OnlyDataset(result).boreholes;
  ASSERT_EQ(boreholes.size(), 1u);
  EXPECT_NEAR(boreholes[0].stationMetres, 5.0, kTolerance);
  EXPECT_NEAR(boreholes[0].lateralOffsetMetres, 1.0, kTolerance);

  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)BuildSiteSectionGeology(kFrame, section, inputs, stop.get_token()), ModelImportCancelled);
}

} // namespace
} // namespace container::util

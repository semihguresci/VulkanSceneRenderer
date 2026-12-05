#include "Container/geometry/TerrainSurface.h"

#include "Container/utility/ModelImportCancellation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <stdexcept>
#include <utility>

#include <glm/geometric.hpp>

namespace container::geometry {
namespace {

struct Ramp {
  uint32_t width{35}, height{25};
  std::array<double, 6> affine{512345.00012, 0.75, 0.1, 5789012.00034, 0.12, -1.5};
  std::vector<double> values;
  std::vector<uint8_t> mask;

  Ramp() : values(static_cast<size_t>(width) * height), mask(values.size(), 1u) {
    for (uint32_t row = 0; row < height; ++row)
      for (uint32_t column = 0; column < width; ++column)
        values[index(column, row)] = expected(column, row);
  }

  [[nodiscard]] uint32_t index(uint32_t column, uint32_t row) const {
    return row * width + column;
  }

  [[nodiscard]] static double expected(double column, double row) {
    return 75.0 + 3.0 * column + 2.0 * row;
  }

  [[nodiscard]] TerrainGridView view() const {
    return {width, height, affine, values, mask};
  }

  [[nodiscard]] glm::dvec3 raw(double column, double row) const {
    return {affine[0] + affine[1] * column + affine[2] * row,
            affine[3] + affine[4] * column + affine[5] * row,
            expected(column, row)};
  }

  [[nodiscard]] glm::dmat4 project() const {
    // Horizontal metres and source elevation feet, with a rebased project origin.
    glm::dmat4 transform(1.0);
    transform[1] = {0.0, 0.0, -1.0, 0.0};
    transform[2] = {0.0, 0.3048, 0.0, 0.0};
    transform[3] = {-affine[0], -19.0, affine[3], 1.0};
    return transform;
  }
};

using Edge = std::pair<uint32_t, uint32_t>;

[[nodiscard]] std::vector<Edge> Boundary(std::span<const uint32_t> indices) {
  std::map<Edge, unsigned> incidents;
  for (size_t corner = 0; corner < indices.size(); corner += 3u) {
    for (size_t edge = 0; edge < 3u; ++edge) {
      const auto first = indices[corner + edge];
      const auto second = indices[corner + (edge + 1u) % 3u];
      EXPECT_NE(first, second);
      const auto endpoints = std::minmax(first, second);
      ++incidents[{endpoints.first, endpoints.second}];
    }
  }
  std::vector<Edge> boundary;
  for (const auto& [edge, count] : incidents) {
    EXPECT_LE(count, 2u);
    if (count == 1u) boundary.push_back(edge);
  }
  return boundary;
}

[[nodiscard]] double PixelArea(std::span<const uint32_t> indices, uint32_t width) {
  double area = 0.0;
  const auto pixel = [&](uint32_t vertex) {
    return glm::dvec2(vertex % width, vertex / width);
  };
  for (size_t index = 0; index < indices.size(); index += 3u) {
    const auto p = pixel(indices[index]);
    const auto a = pixel(indices[index + 1u]) - p;
    const auto b = pixel(indices[index + 2u]) - p;
    area += std::abs(a.x * b.y - a.y * b.x) * 0.5;
  }
  return area;
}

TEST(TerrainSurfaceTests, SamplesAnalyticRampAtLargeProjectedCoordinatesAndTileEdges) {
  Ramp ramp;
  for (const double column : {0.0, 15.0, 15.5, 16.0, 16.125, 34.0}) {
    for (const double row : {0.0, 11.375, 12.0, 24.0}) {
      const auto sample = ramp.raw(column, row);
      const auto result = SampleTerrainElevation(ramp.view(), sample.x, sample.y);
      ASSERT_TRUE(result) << column << ", " << row;
      EXPECT_NEAR(*result, sample.z, 1e-8);
      if (column == std::floor(column) && row == std::floor(row))
        EXPECT_DOUBLE_EQ(*result, sample.z);
    }
  }
  const auto outside = ramp.raw(-0.01, 8.0);
  EXPECT_FALSE(SampleTerrainElevation(ramp.view(), outside.x, outside.y));
}

TEST(TerrainSurfaceTests, DistinguishesMaskedRotatedCropEdgeFromOutsideCoverage) {
  Ramp ramp;
  ramp.affine = {64131.15, 0.5, 0.1, 63317.21, 0.2, -0.4};
  ramp.mask[ramp.index(0, 1)] = 0;

  const auto view = ramp.view();
  const auto maskedEdge = QueryTerrainElevation(view, 64131.25, 63316.81);
  EXPECT_EQ(maskedEdge.coverage, TerrainElevationCoverage::NoData);
  EXPECT_FALSE(SampleTerrainElevation(view, 64131.25, 63316.81));

  const auto outside = QueryTerrainElevation(view, 64131.20, 63316.79);
  EXPECT_EQ(outside.coverage, TerrainElevationCoverage::Outside);

  const auto interior = QueryTerrainElevation(view, 64132.45, 63316.41);
  EXPECT_EQ(interior.coverage, TerrainElevationCoverage::Covered);
  EXPECT_DOUBLE_EQ(interior.elevation, Ramp::expected(2, 3));
}

TEST(TerrainSurfaceTests, SamplingAndPickingNeverInterpolateAcrossNoData) {
  Ramp ramp;
  ramp.mask[ramp.index(7, 10)] = 0;
  const auto invalidCenter = ramp.raw(7.0, 10.0);
  const auto invalidInterior = ramp.raw(7.3, 10.4);
  EXPECT_FALSE(SampleTerrainElevation(ramp.view(), invalidCenter.x, invalidCenter.y));
  EXPECT_FALSE(SampleTerrainElevation(ramp.view(), invalidInterior.x, invalidInterior.y));

  const auto validEdge = ramp.raw(8.0, 10.4);
  const auto sampled = SampleTerrainElevation(ramp.view(), validEdge.x, validEdge.y);
  ASSERT_TRUE(sampled);
  EXPECT_NEAR(*sampled, validEdge.z, 1e-8);

  const auto project = ramp.project();
  const auto invalidPosition = glm::dvec3(project * glm::dvec4(invalidInterior, 1.0));
  EXPECT_FALSE(PickTerrainSurface(ramp.view(), project, invalidPosition + glm::dvec3(0, 10, 0),
                                  {0, -1, 0}));
  const auto validPosition = glm::dvec3(project * glm::dvec4(validEdge, 1.0));
  const auto picked = PickTerrainSurface(ramp.view(), project, validPosition + glm::dvec3(0, 10, 0),
                                         {0, -1, 0});
  ASSERT_TRUE(picked);
  EXPECT_NEAR(picked->elevation, validEdge.z, 1e-8);
  EXPECT_NEAR(picked->projectPosition.y, validPosition.y, 1e-8);
}

TEST(TerrainSurfaceTests, CoarseLevelsHaveExactlyTheFineCropAndHoleBoundaries) {
  Ramp ramp;
  for (uint32_t row = 8; row <= 11; ++row)
    for (uint32_t column = 6; column <= 8; ++column)
      ramp.mask[ramp.index(column, row)] = 0;

  const auto surface = BuildTerrainSurface(ramp.view(), ramp.project());
  ASSERT_FALSE(surface.indices.empty());
  ASSERT_GE(surface.lods.size(), 2u);
  const auto boundary = Boundary(surface.indices);
  const double area = PixelArea(surface.indices, ramp.width);
  EXPECT_LT(area, static_cast<double>((ramp.width - 1u) * (ramp.height - 1u)));
  size_t previous = surface.indices.size();
  float previousError = 0.0f;
  for (const auto& level : surface.lods) {
    EXPECT_EQ(Boundary(level.indices), boundary);
    EXPECT_DOUBLE_EQ(PixelArea(level.indices, ramp.width), area);
    EXPECT_TRUE(std::ranges::all_of(level.indices, [&](uint32_t vertex) {
      return vertex < ramp.mask.size() && ramp.mask[vertex] != 0u;
    }));
    EXPECT_LT(level.indices.size(), previous);
    EXPECT_GE(level.maxError, previousError);
    EXPECT_GT(level.maxError, 0.0f);
    previous = level.indices.size();
    previousError = level.maxError;
  }
}

TEST(TerrainSurfaceTests, RayCanTouchAValidVertexWhenLeavingTheCrop) {
  const std::array<double, 9> heights{};
  const std::array<uint8_t, 9> mask{1, 0, 1, 1, 1, 1, 1, 1, 1};
  const TerrainGridView grid{3, 3, {0, 1, 0, 0, 0, -1}, heights, mask};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};
  const auto picked = PickTerrainSurface(grid, project, {1.25, 0.75, 0.25}, {1.0, -1.0, 1.0});
  ASSERT_TRUE(picked);
  EXPECT_DOUBLE_EQ(picked->rayParameter, 0.75);
  EXPECT_EQ(picked->projectPosition, glm::dvec3(2.0, 0.0, 1.0));
}

TEST(TerrainSurfaceTests, MeshHasUpwardWindingAfterProjectAxesAndVerticalUnitConversion) {
  Ramp ramp;
  const auto surface = BuildTerrainSurface(ramp.view(), ramp.project());
  ASSERT_EQ(surface.vertices.size(), ramp.values.size());
  const auto& first = surface.vertices[surface.indices[0]];
  const auto& second = surface.vertices[surface.indices[1]];
  const auto& third = surface.vertices[surface.indices[2]];
  const auto normal = glm::cross(second.position - first.position, third.position - first.position);
  EXPECT_GT(normal.y, 0.0f);
  EXPECT_GT(first.normal.y, 0.0f);
  EXPECT_NEAR(glm::length(first.normal), 1.0f, 1e-6f);
  const auto target = ramp.raw(24.0, 17.0);
  const auto expected = glm::dvec3(ramp.project() * glm::dvec4(target, 1.0));
  const auto& actual = surface.vertices[ramp.index(24, 17)].position;
  EXPECT_NEAR(actual.x, expected.x, 1e-6);
  EXPECT_NEAR(actual.y, expected.y, 3e-6);
  EXPECT_NEAR(actual.z, expected.z, 1e-6);
}

TEST(TerrainSurfaceTests, ObliqueRayUsesOriginalTrianglesDespiteCoarseGeometry) {
  Ramp ramp;
  ramp.values[ramp.index(16, 13)] += 2.25;
  const auto surface = BuildTerrainSurface(ramp.view(), ramp.project());
  ASSERT_FALSE(surface.lods.empty());

  const auto raw = ramp.raw(16.25, 13.5);
  const auto original = SampleTerrainElevation(ramp.view(), raw.x, raw.y);
  ASSERT_TRUE(original);
  EXPECT_NEAR(*original, raw.z + 2.25 * 0.5, 1e-8);
  const auto project = ramp.project();
  const auto expected = glm::dvec3(project * glm::dvec4(raw.x, raw.y, *original, 1.0));
  const glm::dvec3 direction{0.2, -2.5, 0.95};
  const double t = 33.0;
  const auto picked = PickTerrainSurface(ramp.view(), project, expected - t * direction, direction);
  ASSERT_TRUE(picked);
  EXPECT_NEAR(picked->rayParameter, t, 1e-8);
  EXPECT_NEAR(picked->easting, raw.x, 1e-8);
  EXPECT_NEAR(picked->northing, raw.y, 1e-8);
  EXPECT_NEAR(picked->elevation, *original, 1e-8);
  EXPECT_NEAR(glm::distance(picked->projectPosition, expected), 0.0, 1e-8);

  const auto sightline = TraceTerrainSightline(ramp.view(), project,
      expected - direction, expected + direction);
  ASSERT_TRUE(sightline.obstruction);
  EXPECT_FALSE(sightline.firstMissingParameter);
  EXPECT_NEAR(sightline.obstruction->rayParameter, .5, 1e-8);
  EXPECT_NEAR(glm::distance(sightline.obstruction->projectPosition, expected), 0.0, 1e-8);
}

glm::dmat4 UnitTerrainToProject() {
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};
  return project;
}

TEST(TerrainSurfaceTests, FilterCanSelectTheSecondIntersectionInOneCell) {
  const std::array<double, 4> heights{0.0, 2.0, 2.0, 0.0};
  const TerrainGridView grid{2, 2, {0, 1, 0, 0, 0, 1}, heights, {}};
  const auto project = UnitTerrainToProject();
  const glm::dvec3 origin{0.0, 0.5, -0.5};
  const glm::dvec3 direction{1.0, 0.0, 0.0};

  // The ray crosses both slopes of this cell at project X = .25 and .75.
  const auto nearest = PickTerrainSurface(grid, project, origin, direction);
  ASSERT_TRUE(nearest);
  EXPECT_DOUBLE_EQ(nearest->rayParameter, 0.25);

  const auto visible = PickTerrainSurface(grid, project, origin, direction,
      [](const glm::dvec3& position) { return position.x >= 0.75; });
  ASSERT_TRUE(visible);
  EXPECT_DOUBLE_EQ(visible->rayParameter, 0.75);
  EXPECT_EQ(visible->projectPosition, glm::dvec3(0.75, 0.5, -0.5));
  EXPECT_DOUBLE_EQ(visible->easting, 0.75);
  EXPECT_DOUBLE_EQ(visible->northing, 0.5);
  EXPECT_DOUBLE_EQ(visible->elevation, 0.5);
}

TEST(TerrainSurfaceTests, FilterSkipsClippedCellsAndPreservesUnfilteredSightline) {
  const std::array<double, 10> heights{0, 2, 0, 2, 0, 0, 2, 0, 2, 0};
  const TerrainGridView grid{5, 2, {0, 1, 0, 0, 0, 1}, heights, {}};
  const auto project = UnitTerrainToProject();
  const glm::dvec3 origin{-0.25, 0.5, -0.5};
  const glm::dvec3 direction{2.0, 0.0, 0.0};
  const auto insideBox = [](const glm::dvec3& position) {
    return position.x >= 1.75 && position.x <= 2.25;
  };

  const auto inside = PickTerrainSurface(grid, project, origin, direction, insideBox);
  ASSERT_TRUE(inside);
  EXPECT_DOUBLE_EQ(inside->rayParameter, 1.0);
  EXPECT_EQ(inside->projectPosition, glm::dvec3(1.75, 0.5, -0.5));

  // The section removes the first crossing and the inverted box removes the
  // two on its faces, leaving the far slope in the fourth cell.
  const auto outside = PickTerrainSurface(grid, project, origin, direction,
      [&](const glm::dvec3& position) { return position.x >= 1.0 && !insideBox(position); });
  ASSERT_TRUE(outside);
  EXPECT_DOUBLE_EQ(outside->rayParameter, 2.0);
  EXPECT_EQ(outside->projectPosition, glm::dvec3(3.75, 0.5, -0.5));
  EXPECT_FALSE(PickTerrainSurface(grid, project, origin, direction,
      [](const glm::dvec3& position) { return position.x >= 4.0; }));

  const auto sightline = TraceTerrainSightline(grid, project, {0.0, 0.5, -0.5}, {4.0, 0.5, -0.5});
  ASSERT_TRUE(sightline.obstruction);
  EXPECT_FALSE(sightline.firstMissingParameter);
  EXPECT_DOUBLE_EQ(sightline.obstruction->rayParameter, 0.0625);
  EXPECT_EQ(sightline.obstruction->projectPosition, glm::dvec3(0.25, 0.5, -0.5));
}

TEST(TerrainSurfaceTests, FiniteSightlineGainsAndLosesCoverageAcrossAKnownRidge) {
  std::array<double, 21> heights{};
  const TerrainGridView grid{7, 3, {0, 1, 0, 0, 0, 1}, heights, {}};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};
  const glm::dvec3 low(.25, .8, -.75);
  const glm::dvec3 target(5.75, .8, -.75);

  const auto flat = TraceTerrainSightline(grid, project, low, target);
  EXPECT_FALSE(flat.obstruction);
  EXPECT_FALSE(flat.firstMissingParameter);

  for (size_t row = 0; row < 3; ++row) heights[row * 7 + 3] = 4.0;
  const auto ridge = TraceTerrainSightline(grid, project, low, target);
  ASSERT_TRUE(ridge.obstruction);
  EXPECT_FALSE(ridge.firstMissingParameter);
  EXPECT_NEAR(ridge.obstruction->rayParameter, (2.2 - low.x) / (target.x - low.x), 1e-12);
  EXPECT_NEAR(glm::distance(ridge.obstruction->projectPosition, {2.2, .8, -.75}), 0.0, 1e-12);

  const auto high = TraceTerrainSightline(grid, project, {.25, 10.0, -.75}, target);
  EXPECT_FALSE(high.obstruction);
  EXPECT_FALSE(high.firstMissingParameter);

  const auto groundMount = TraceTerrainSightline(grid, project, {.25, 0.0, -.75}, target);
  ASSERT_TRUE(groundMount.obstruction);
  EXPECT_GT(groundMount.obstruction->projectPosition.x, 2.0);
  EXPECT_FALSE(groundMount.firstMissingParameter);

  const auto beforeRidge = TraceTerrainSightline(grid, project, low, {1.8, .8, -.75});
  EXPECT_FALSE(beforeRidge.obstruction);
  EXPECT_FALSE(beforeRidge.firstMissingParameter);
}

TEST(TerrainSurfaceTests, SightlineReportsMissingBeforeAKnownRidgeAndAlongAnUnblockedRay) {
  std::array<double, 21> heights{};
  for (size_t row = 0; row < 3; ++row) heights[row * 7 + 4] = 4.0;
  std::array<uint8_t, 21> mask;
  mask.fill(1);
  const TerrainGridView grid{7, 3, {0, 1, 0, 0, 0, 1}, heights, mask};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};
  const glm::dvec3 start(.25, .8, -.75);
  const glm::dvec3 target(5.75, .8, -.75);

  mask[2] = 0;
  const auto missingFirst = TraceTerrainSightline(grid, project, start, target);
  ASSERT_TRUE(missingFirst.firstMissingParameter);
  ASSERT_TRUE(missingFirst.obstruction);
  EXPECT_NEAR(*missingFirst.firstMissingParameter, (1.0 - start.x) / (target.x - start.x), 1e-12);
  EXPECT_NEAR(missingFirst.obstruction->easting, 3.2, 1e-12);
  EXPECT_LT(*missingFirst.firstMissingParameter, missingFirst.obstruction->rayParameter);

  const auto missingWithoutHit = TraceTerrainSightline(grid, project, {.25, 8.0, -.75}, {5.75, 8.0, -.75});
  EXPECT_FALSE(missingWithoutHit.obstruction);
  EXPECT_EQ(missingWithoutHit.firstMissingParameter, missingFirst.firstMissingParameter);

  mask.fill(1);
  mask[6] = 0;
  const auto blockedFirst = TraceTerrainSightline(grid, project, start, target);
  ASSERT_TRUE(blockedFirst.obstruction);
  EXPECT_FALSE(blockedFirst.firstMissingParameter);
}

TEST(TerrainSurfaceTests, SightlineDoesNotExtrapolateBeyondTheCropOrAcrossInvalidEdgeCells) {
  const std::array<double, 9> heights{};
  std::array<uint8_t, 9> mask{0, 0, 0, 1, 1, 1, 1, 1, 1};
  const TerrainGridView grid{3, 3, {0, 1, 0, 0, 0, 1}, heights, mask};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};

  const auto edge = TraceTerrainSightline(grid, project, {.5, 1.0, -1.0}, {2, 1.0, -1.0});
  EXPECT_FALSE(edge.obstruction);
  EXPECT_FALSE(edge.firstMissingParameter);

  const auto exits = TraceTerrainSightline(grid, project, {.5, 1.0, -1.0}, {3, 1.0, -1.0});
  EXPECT_FALSE(exits.obstruction);
  ASSERT_TRUE(exits.firstMissingParameter);
  EXPECT_NEAR(*exits.firstMissingParameter, 1.5 / 2.5, 1e-12);

  const auto startsOutside = TraceTerrainSightline(grid, project, {-1, 1.0, -1.0}, {1, 1.0, -1.0});
  EXPECT_FALSE(startsOutside.obstruction);
  EXPECT_EQ(startsOutside.firstMissingParameter, 0.0);

  const auto targetContact = TraceTerrainSightline(grid, project, {.5, 1.0, -1.0}, {.5, 0.0, -1.0});
  ASSERT_TRUE(targetContact.obstruction);
  EXPECT_DOUBLE_EQ(targetContact.obstruction->rayParameter, 1.0);
  EXPECT_FALSE(targetContact.firstMissingParameter);

  mask[6] = mask[7] = mask[8] = 0;
  const auto missingBothSides = TraceTerrainSightline(grid, project, {.5, 1.0, -1.0}, {1.5, 1.0, -1.0});
  EXPECT_FALSE(missingBothSides.obstruction);
  EXPECT_EQ(missingBothSides.firstMissingParameter, 0.0);
}

TEST(TerrainSurfaceTests, SectionClipsToCropAndSplitsAtOriginalTriangleDiagonal) {
  const std::array elevations{10.0, 12.0, 13.0, 20.0};
  const TerrainGridView grid{2, 2, {0, 1, 0, 0, 0, 1}, elevations, {}};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};

  const auto profile = BuildTerrainSectionProfile(grid, project, {-1.0, -0.25}, {2.0, -0.25});
  ASSERT_EQ(profile.size(), 2u);
  EXPECT_DOUBLE_EQ(profile[0].fromStationMetres, 1.0);
  EXPECT_DOUBLE_EQ(profile[0].toStationMetres, 1.25);
  EXPECT_DOUBLE_EQ(profile[0].fromProjectHeightMetres, 10.75);
  EXPECT_DOUBLE_EQ(profile[0].toProjectHeightMetres, 12.5);
  EXPECT_DOUBLE_EQ(profile[1].fromStationMetres, 1.25);
  EXPECT_DOUBLE_EQ(profile[1].toStationMetres, 2.0);
  EXPECT_DOUBLE_EQ(profile[1].fromProjectHeightMetres, 12.5);
  EXPECT_DOUBLE_EQ(profile[1].toProjectHeightMetres, 14.0);
  EXPECT_TRUE(BuildTerrainSectionProfile(grid, project, {-1.0, -1.0}, {0.0, -1.0}).empty());
  EXPECT_TRUE(BuildTerrainSectionProfile(grid, project, {0.5, -0.5}, {0.5, -0.5}).empty());
}

TEST(TerrainSurfaceTests, SectionOnRotatedAffinePreservesPhysicalStationsAndRealGapWhenReversed) {
  Ramp ramp;
  ramp.mask[ramp.index(7, 10)] = 0u;
  constexpr double row = 10.5;
  constexpr double startColumn = 5.5;
  constexpr double endColumn = 9.5;
  glm::dmat4 rotation(1.0);
  rotation[0] = {0.6, 0.0, -0.8, 0.0};
  rotation[2] = {0.8, 0.0, 0.6, 0.0};
  const auto project = rotation * ramp.project();
  const auto point = [&](double column) {
    const auto p = project * glm::dvec4(ramp.raw(column, row), 1.0);
    return glm::dvec2(p.x, p.z);
  };
  const double pixelMetres = std::hypot(ramp.affine[1], ramp.affine[4]);
  const double lengthMetres = (endColumn - startColumn) * pixelMetres;
  const double gapStart = (6.0 - startColumn) * pixelMetres;
  const double gapEnd = (8.0 - startColumn) * pixelMetres;
  const auto profile = BuildTerrainSectionProfile(ramp.view(), project, point(startColumn), point(endColumn));
  ASSERT_FALSE(profile.empty());
  EXPECT_NEAR(profile.front().fromStationMetres, 0.0, 1e-8);
  EXPECT_NEAR(profile.back().toStationMetres, lengthMetres, 1e-8);
  const auto expectedHeight = [&](double station) {
    return Ramp::expected(startColumn + station / pixelMetres, row) * 0.3048 - 19.0;
  };
  bool foundGap = false;
  for (size_t i = 0; i < profile.size(); ++i) {
    const auto& segment = profile[i];
    EXPECT_LT(segment.fromStationMetres, segment.toStationMetres);
    EXPECT_NEAR(segment.fromProjectHeightMetres, expectedHeight(segment.fromStationMetres), 1e-8);
    EXPECT_NEAR(segment.toProjectHeightMetres, expectedHeight(segment.toStationMetres), 1e-8);
    EXPECT_TRUE(segment.toStationMetres <= gapStart + 1e-8 || segment.fromStationMetres >= gapEnd - 1e-8);
    if (i > 0 && segment.fromStationMetres - profile[i - 1].toStationMetres > 1e-8) {
      EXPECT_NEAR(profile[i - 1].toStationMetres, gapStart, 1e-8);
      EXPECT_NEAR(segment.fromStationMetres, gapEnd, 1e-8);
      foundGap = true;
    }
  }
  EXPECT_TRUE(foundGap);

  const auto reverse = BuildTerrainSectionProfile(ramp.view(), project, point(endColumn), point(startColumn));
  ASSERT_EQ(reverse.size(), profile.size());
  for (size_t i = 0; i < profile.size(); ++i) {
    const auto& forward = profile[i];
    const auto& back = reverse[reverse.size() - i - 1];
    EXPECT_NEAR(back.fromStationMetres, lengthMetres - forward.toStationMetres, 1e-8);
    EXPECT_NEAR(back.toStationMetres, lengthMetres - forward.fromStationMetres, 1e-8);
    EXPECT_NEAR(back.fromProjectHeightMetres, forward.toProjectHeightMetres, 1e-8);
    EXPECT_NEAR(back.toProjectHeightMetres, forward.fromProjectHeightMetres, 1e-8);
  }
}

TEST(TerrainSurfaceTests, SectionOnGridEdgeSelectsACompleteIncidentCellWithoutBridgingADoubleGap) {
  const std::array elevations{0.0, 1.0, 2.0, 1.0, 2.0, 3.0, 2.0, 3.0, 4.0};
  std::array<uint8_t, 9> mask{1, 0, 1, 1, 1, 1, 1, 1, 1};
  const TerrainGridView grid{3, 3, {0, 1, 0, 0, 0, 1}, elevations, mask};
  glm::dmat4 project(1.0);
  project[1] = {0.0, 0.0, -1.0, 0.0};
  project[2] = {0.0, 1.0, 0.0, 0.0};

  const auto edge = BuildTerrainSectionProfile(grid, project, {0.0, -1.0}, {2.0, -1.0});
  ASSERT_EQ(edge.size(), 2u);
  EXPECT_DOUBLE_EQ(edge[0].fromStationMetres, 0.0);
  EXPECT_DOUBLE_EQ(edge[0].toStationMetres, 1.0);
  EXPECT_DOUBLE_EQ(edge[0].fromProjectHeightMetres, 1.0);
  EXPECT_DOUBLE_EQ(edge[1].fromStationMetres, 1.0);
  EXPECT_DOUBLE_EQ(edge[1].toStationMetres, 2.0);
  EXPECT_DOUBLE_EQ(edge[1].toProjectHeightMetres, 3.0);

  mask[7] = 0u;
  EXPECT_TRUE(BuildTerrainSectionProfile(grid, project, {0.0, -1.0}, {2.0, -1.0}).empty());
}

TEST(TerrainSurfaceTests, ValidatesDimensionsMaskAndAffineBeforeBuilding) {
  Ramp ramp;
  auto invalid = ramp.view();
  invalid.width = static_cast<uint32_t>(kMaxTerrainGridSamples + 1u);
  EXPECT_THROW((void)BuildTerrainSurface(invalid, ramp.project()), std::invalid_argument);
  invalid = ramp.view();
  invalid.valid = invalid.valid.first(2u);
  EXPECT_THROW((void)BuildTerrainSurface(invalid, ramp.project()), std::invalid_argument);
  invalid = ramp.view();
  invalid.pixelCenterTransform[2] = invalid.pixelCenterTransform[1];
  invalid.pixelCenterTransform[5] = invalid.pixelCenterTransform[4];
  EXPECT_THROW((void)SampleTerrainElevation(invalid, 0, 0), std::invalid_argument);
  std::stop_source stop;
  stop.request_stop();
  EXPECT_THROW((void)BuildTerrainSurface(ramp.view(), ramp.project(), stop.get_token()),
               util::ModelImportCancelled);
}

} // namespace
} // namespace container::geometry

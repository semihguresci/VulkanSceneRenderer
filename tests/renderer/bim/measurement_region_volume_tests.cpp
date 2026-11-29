#include "Container/renderer/bim/MeasurementRegionClip.h"
#include "Container/renderer/bim/MeasurementRegionVolume.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>

namespace container::renderer {
namespace {

using Face = std::array<uint32_t, 3>;
using Status = MeasurementRegionVolumeStatus;
constexpr std::array kCube{
    glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(1, 1, 0), glm::dvec3(0, 1, 0),
    glm::dvec3(0, 0, 1), glm::dvec3(1, 0, 1), glm::dvec3(1, 1, 1), glm::dvec3(0, 1, 1),
};
constexpr std::array kCubeFaces{
    Face{0, 3, 2}, Face{0, 2, 1}, Face{4, 5, 6}, Face{4, 6, 7}, Face{0, 1, 5}, Face{0, 5, 4},
    Face{1, 2, 6}, Face{1, 6, 5}, Face{2, 3, 7}, Face{2, 7, 6}, Face{3, 0, 4}, Face{3, 4, 7},
};

struct Source {
  void add(std::span<const glm::dvec3> points, std::span<const Face> faces) {
    for (const auto &indices : faces) {
      triangles.push_back({static_cast<uint32_t>(triangles.size()),
          {vertexBase + indices[0], vertexBase + indices[1], vertexBase + indices[2]},
          {points[indices[0]], points[indices[1]], points[indices[2]]}});
    }
    vertexBase += static_cast<uint32_t>(points.size());
  }

  void cube(glm::dvec3 origin, glm::dvec3 dimensions, size_t faces = kCubeFaces.size()) {
    auto points = kCube;
    for (auto &point : points) point = origin + point * dimensions;
    add(points, std::span{kCubeFaces}.first(faces));
  }

  MeasurementValidatedSolidSelection validate() const {
    std::vector<uint32_t> ids(triangles.size());
    std::iota(ids.begin(), ids.end(), 0u);
    return ValidateSelectedSolidVolume(MeasurementSurfaceTopology(triangles), ids);
  }

  uint32_t vertexBase{};
  std::vector<MeasurementSurfaceTriangle> triangles;
};

void ExpectVolume(const MeasurementRegionVolumeEntry &entry, double volume,
                  Status status = Status::Clipped, double tolerance = 1e-9) {
  EXPECT_EQ(entry.status, status);
  ASSERT_TRUE(entry.materialVolumeWorld);
  EXPECT_NEAR(*entry.materialVolumeWorld, volume, tolerance);
}

TEST(MeasurementRegionVolume, BisectsBoxAndBoundsBooleanPreviewWithoutChangingQuantity) {
  Source source;
  source.cube({0, 0, 0}, {2, 3, 4});
  const auto validated = source.validate();
  const MeasurementRegionBox box{.center = {0, 1.5, 2}, .dimensions = {2, 3, 4}};
  const auto clipped = MeasureRegionMaterialVolume(validated, box);
  ASSERT_TRUE(clipped.validRegion);
  ASSERT_EQ(clipped.entries.size(), 1u);
  ExpectVolume(clipped.entries.front(), 12.0);
  EXPECT_FALSE(clipped.previewTruncated);
  EXPECT_TRUE(std::ranges::any_of(clipped.clippedBoundaryTriangles, [](const auto &triangle) {
    return std::ranges::all_of(triangle, [](glm::dvec3 point) { return std::abs(point.x - 1.0) < 1e-9; });
  }));
  const auto limited = MeasureRegionMaterialVolume(validated, box, 2);
  ASSERT_EQ(limited.entries.size(), 1u);
  ExpectVolume(limited.entries.front(), 12.0);
  EXPECT_EQ(limited.clippedBoundaryTriangles.size(), 2u);
  EXPECT_TRUE(limited.previewTruncated);
}

TEST(MeasurementRegionVolume, RotatedRegionAndReflectedNonuniformSourceAtFarOrigin) {
  Source source;
  const glm::dvec3 shift{1e8, -2e8, 3e8};
  MeasurementRegionBox box{.rotationDegrees = {21, 38, -13}, .dimensions = {2, 3, 4}};
  const auto axes = MeasurementRegionBoxAxes(box);
  ASSERT_TRUE(axes);
  auto points = kCube;
  for (auto &point : points) point = shift + *axes * (point * glm::dvec3(-2, 3, 4));
  source.add(points, kCubeFaces);
  box.center = shift + *axes * glm::dvec3(0, 1.5, 2);
  const auto clipped = MeasureRegionMaterialVolume(source.validate(), box);
  ASSERT_TRUE(clipped.validRegion);
  ASSERT_EQ(clipped.entries.size(), 1u);
  ExpectVolume(clipped.entries.front(), 12.0, Status::Clipped, 2e-6);
  ASSERT_FALSE(clipped.clippedBoundaryTriangles.empty());
  const auto frame = MakeMeasurementRegionClipFrame(box);
  ASSERT_TRUE(frame);
  for (const auto &triangle : clipped.clippedBoundaryTriangles) {
    for (const auto &point : triangle)
      EXPECT_LE(std::abs(frame->toLocal(point).x), 1.0 + 2e-7);
  }
}

TEST(MeasurementRegionVolume, CavityParityAndDisjointSolidsSurviveClipping) {
  Source source;
  source.cube({0, 0, 0}, {3, 3, 3});
  source.cube({1, 1, 1}, {1, 1, 1});
  source.cube({5, 0, 0}, {1, 1, 1});
  const auto selection = source.validate();
  ASSERT_EQ(selection.solids.size(), 2u);
  ASSERT_EQ(selection.solids.front().cavities.size(), 1u);
  const auto clipped = MeasureRegionMaterialVolume(
      selection, {.center = {0.5, 1.5, 1.5}, .dimensions = {2, 3, 3}});
  ASSERT_EQ(clipped.entries.size(), 2u);
  ExpectVolume(clipped.entries[0], 13.0);
  EXPECT_EQ(clipped.entries[0].cavityCount, 1u);
  ExpectVolume(clipped.entries[1], 0.0, Status::Empty);

  const auto innerVoid = MeasureRegionMaterialVolume(
      selection, {.center = {1.5, 1.5, 1.5}, .dimensions = {0.5, 0.5, 0.5}});
  ASSERT_EQ(innerVoid.entries.size(), 2u);
  ExpectVolume(innerVoid.entries[0], 0.0, Status::Empty);
  ExpectVolume(innerVoid.entries[1], 0.0, Status::Empty);
  EXPECT_TRUE(innerVoid.clippedBoundaryTriangles.empty());
}

TEST(MeasurementRegionVolume, RegionInsideTheMaterialHasVolumeWithoutAnyVisibleSourceFacet) {
  Source source;
  source.cube({0, 0, 0}, {2, 3, 4});
  const auto clipped = MeasureRegionMaterialVolume(source.validate(),
      {.center = {0.5, 0.5, 0.5}, .dimensions = {0.5, 0.5, 0.5}});
  ASSERT_EQ(clipped.entries.size(), 1u);
  ExpectVolume(clipped.entries.front(), 0.125);
  EXPECT_FALSE(clipped.clippedBoundaryTriangles.empty());
}

TEST(MeasurementRegionVolume, UsesTetrahedronInteriorAndReportsDistantAndTouchingRegionsEmpty) {
  Source source;
  const std::array points{glm::dvec3(0, 0, 0), glm::dvec3(2, 0, 0),
                          glm::dvec3(0, 3, 0), glm::dvec3(0, 0, 4)};
  const std::array faces{Face{0, 2, 1}, Face{0, 1, 3}, Face{0, 3, 2}, Face{1, 2, 3}};
  source.add(points, faces);
  const auto selection = source.validate();
  const auto partial = MeasureRegionMaterialVolume(
      selection, {.center = {0, 1.5, 2}, .dimensions = {2, 3, 4}});
  ASSERT_EQ(partial.entries.size(), 1u);
  ExpectVolume(partial.entries.front(), 3.5);
  for (double centerX : {3.0, 10.0}) {
    const auto empty = MeasureRegionMaterialVolume(
        selection, {.center = {centerX, 1.5, 2}, .dimensions = {2, 3, 4}});
    ASSERT_EQ(empty.entries.size(), 1u);
    ExpectVolume(empty.entries.front(), 0.0, Status::Empty);
    EXPECT_TRUE(empty.clippedBoundaryTriangles.empty());
  }
}

TEST(MeasurementRegionVolume, NeverPromotesAnOpenSurfaceOrUnsupportedRegionToASolid) {
  Source source;
  source.cube({0, 0, 0}, {2, 3, 4}, 10);
  const auto selection = source.validate();
  const auto open = MeasureRegionMaterialVolume(
      selection, {.center = {0, 1.5, 2}, .dimensions = {2, 3, 4}});
  ASSERT_TRUE(open.validRegion);
  ASSERT_EQ(open.entries.size(), 1u);
  EXPECT_EQ(open.entries.front().status, Status::InvalidSource);
  EXPECT_EQ(open.entries.front().sourceStatus, MeasurementSolidVolumeStatus::Open);
  EXPECT_FALSE(open.entries.front().materialVolumeWorld);
  EXPECT_FALSE(open.offendingEdges.empty());

  for (const glm::dvec3 dimensions : {glm::dvec3(1, 0, 1), glm::dvec3(1e150)}) {
    const auto invalid = MeasureRegionMaterialVolume(selection, {.dimensions = dimensions});
    EXPECT_FALSE(invalid.validRegion);
    EXPECT_TRUE(invalid.entries.empty());
  }
}

TEST(MeasurementRegionVolume, InvalidBooleanInputDoesNotHideIndependentValidResult) {
  Source source;
  source.cube({0, 0, 0}, {2, 3, 4});
  source.cube({0, 8, 0}, {2, 3, 4});
  auto selection = source.validate();
  ASSERT_EQ(selection.solids.size(), 2u);
  selection.solids[0].exterior.pop_back();
  const auto clipped = MeasureRegionMaterialVolume(
      selection, {.center = {0, 5.5, 2}, .dimensions = {2, 11, 4}});
  ASSERT_EQ(clipped.entries.size(), 2u);
  EXPECT_EQ(clipped.entries[0].status, Status::BooleanFailed);
  EXPECT_FALSE(clipped.entries[0].materialVolumeWorld);
  ExpectVolume(clipped.entries[1], 12.0);
}

} // namespace
} // namespace container::renderer

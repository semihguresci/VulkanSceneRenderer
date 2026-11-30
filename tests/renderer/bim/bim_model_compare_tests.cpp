#include "Container/renderer/bim/BimModelCompare.h"

#include <gtest/gtest.h>
#include <glm/vec2.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {

using container::renderer::BimModelCompareBounds;
using container::renderer::BimModelCompareChangeKind;
using container::renderer::BimModelCompareElement;
using container::renderer::BimModelCompareOptions;
using container::renderer::compareBimModels;

[[nodiscard]] BimModelCompareBounds bounds(glm::dvec3 min, glm::dvec3 max) {
  return {.valid = true, .min = min, .max = max};
}

[[nodiscard]] bool hasChange(
    const std::vector<container::renderer::BimModelCompareChange>& changes,
    BimModelCompareChangeKind kind, std::string_view identity) {
  return std::ranges::any_of(changes, [kind, identity](const auto& change) {
    return change.kind == kind && change.identity == identity;
  });
}

TEST(BimModelCompareTests, DetectsAddedAndRemovedByGuidOrSourceId) {
  const std::array before{
      BimModelCompareElement{.guid = "guid-wall",
                             .type = "IfcWall",
                             .storey = "Level 01"},
      BimModelCompareElement{.sourceId = "#legacy-door",
                             .type = "IfcDoor",
                             .storey = "Level 01"},
  };
  const std::array after{
      BimModelCompareElement{.guid = "guid-wall",
                             .type = "IfcWall",
                             .storey = "Level 01"},
      BimModelCompareElement{.sourceId = "#new-window",
                             .type = "IfcWindow",
                             .storey = "Level 02"},
  };

  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 2u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::Removed,
                        "#legacy-door"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::Added,
                        "#new-window"));
}

TEST(BimModelCompareTests, DetectsChangedTypeStoreyMaterialAndBounds) {
  const std::array before{
      BimModelCompareElement{.guid = "guid-wall",
                             .type = "IfcWall",
                             .storey = "Level 01",
                             .material = "Concrete",
                             .bounds = bounds({0.0f, 0.0f, 0.0f},
                                              {1.0f, 1.0f, 1.0f})},
  };
  const std::array after{
      BimModelCompareElement{.guid = "guid-wall",
                             .type = "IfcDoor",
                             .storey = "Level 02",
                             .material = "Timber",
                             .bounds = bounds({0.0f, 0.0f, 0.0f},
                                              {2.0f, 1.0f, 1.0f})},
  };

  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 4u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedType,
                        "guid-wall"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedStorey,
                        "guid-wall"));
  EXPECT_TRUE(hasChange(result.changes,
                        BimModelCompareChangeKind::ChangedMaterial,
                        "guid-wall"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedBounds,
                        "guid-wall"));
}

TEST(BimModelCompareTests, IgnoresBoundsWithinTolerance) {
  const std::array before{
      BimModelCompareElement{.guid = "guid-slab",
                             .type = "IfcSlab",
                             .bounds = bounds({0.0f, 0.0f, 0.0f},
                                              {1.0f, 1.0f, 1.0f})},
  };
  const std::array after{
      BimModelCompareElement{.guid = "guid-slab",
                             .type = "IfcSlab",
                             .bounds = bounds({0.0001f, 0.0f, 0.0f},
                                              {1.0001f, 1.0f, 1.0f})},
  };

  const auto result = compareBimModels(
      before, after,
      container::renderer::BimModelCompareOptions{.boundsTolerance = 0.001f});

  EXPECT_TRUE(result.changes.empty());
}

TEST(BimModelCompareTests, MillimetreBoundsToleranceHoldsAtProjectedEasting) {
  constexpr double easting = 500000.0155;
  const std::array before{
      BimModelCompareElement{.guid = "wall",
                             .bounds = bounds({easting, 0.0, 0.0},
                                              {easting + 3.0, 2.0, 1.0})},
  };
  auto after = before;
  after[0].bounds.min.x += 0.0003;
  after[0].bounds.max.x += 0.0003;
  EXPECT_TRUE(compareBimModels(before, after).changes.empty());

  after[0].bounds.min.x += 0.001;
  after[0].bounds.max.x += 0.001;
  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedBounds,
                        "wall"));
}

TEST(BimModelCompareTests, MatchesChangedGuidByStableSourceId) {
  const std::array before{
      BimModelCompareElement{.guid = "old-guid",
                             .sourceId = "#stable-door",
                             .type = "IfcDoor",
                             .storey = "Level 01",
                             .material = "Timber"},
  };
  const std::array after{
      BimModelCompareElement{.guid = "new-guid",
                             .sourceId = "#stable-door",
                             .type = "IfcDoor",
                             .storey = "Level 02",
                             .material = "Timber"},
  };

  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedStorey,
                        "#stable-door"));
}

TEST(BimModelCompareTests, DuplicateGuidsAreAmbiguousWithoutGuessing) {
  const std::array before{
      BimModelCompareElement{.guid = "dup-guid",
                             .type = "IfcWall",
                             .storey = "Level 01"},
      BimModelCompareElement{.guid = "dup-guid",
                             .type = "IfcDoor",
                             .storey = "Level 01"},
  };
  const std::array after{
      BimModelCompareElement{.guid = "dup-guid",
                             .type = "IfcWall",
                             .storey = "Level 01"},
      BimModelCompareElement{.guid = "dup-guid",
                             .type = "IfcWindow",
                             .storey = "Level 01"},
  };

  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_EQ(result.changes.front().kind,
            BimModelCompareChangeKind::AmbiguousIdentity);
  EXPECT_EQ(result.changes.front().identity, "dup-guid");
  EXPECT_EQ(result.changes.front().beforeIndex, std::numeric_limits<size_t>::max());
  EXPECT_EQ(result.changes.front().afterIndex, std::numeric_limits<size_t>::max());
  EXPECT_EQ(result.changes.front().beforeValue, "2 occurrences");
  EXPECT_EQ(result.changes.front().afterValue, "2 occurrences");
}

TEST(BimModelCompareTests, DuplicateFallbackIdsAreAmbiguousWithDifferentCounts) {
  const std::array before{
      BimModelCompareElement{.sourceId = "#dup-source", .type = "IfcWall"},
      BimModelCompareElement{.sourceId = "#dup-source", .type = "IfcDoor"},
  };
  const std::array after{
      BimModelCompareElement{.sourceId = "#dup-source", .type = "IfcWall"},
  };

  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_EQ(result.changes.front().kind, BimModelCompareChangeKind::AmbiguousIdentity);
  EXPECT_EQ(result.changes.front().identity, "#dup-source");
  EXPECT_EQ(result.changes.front().beforeValue, "2 occurrences");
  EXPECT_EQ(result.changes.front().afterValue, "1 occurrence");
}

TEST(BimModelCompareTests, IfcGuidMatchingDoesNotReuseFileLocalStepLabels) {
  const std::array before{
      BimModelCompareElement{.guid = "old", .sourceId = "#12"},
      BimModelCompareElement{.guid = "same", .sourceId = "#7"},
  };
  const std::array after{
      BimModelCompareElement{.guid = "same", .sourceId = "#311"},
      BimModelCompareElement{.guid = "new", .sourceId = "#12"},
  };
  const auto result = compareBimModels(
      before, after, {.allowSourceIdFallback = false});

  ASSERT_EQ(result.changes.size(), 2u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::Removed, "old"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::Added, "new"));
}

TEST(BimModelCompareTests, MissingIfcGuidsRetainSideQualifiedEvidenceWithoutMatching) {
  const std::array before{
      BimModelCompareElement{.sourceId = "#42", .type = "IfcWall"},
      BimModelCompareElement{.type = "IfcBuilding"},
  };
  const std::array after{
      BimModelCompareElement{.sourceId = "#42", .type = "IfcDoor"},
  };
  const auto result = compareBimModels(
      before, after, {.allowSourceIdFallback = false});

  ASSERT_EQ(result.changes.size(), 3u);
  EXPECT_TRUE(std::ranges::all_of(result.changes, [](const auto& change) {
    return change.kind == BimModelCompareChangeKind::AmbiguousIdentity;
  }));
  const auto& missingBefore = result.changes[0];
  const auto& missingAfter = result.changes[2];
  const size_t absent = std::numeric_limits<size_t>::max();
  EXPECT_EQ(missingBefore.identity, "Missing IFC GlobalId (#42)");
  EXPECT_EQ(missingBefore.beforeIndex, 0u);
  EXPECT_EQ(missingBefore.afterIndex, absent);
  EXPECT_EQ(result.changes[1].identity, "Missing IFC GlobalId");
  EXPECT_EQ(result.changes[1].beforeIndex, 1u);
  EXPECT_EQ(missingAfter.identity, "Missing IFC GlobalId (#42)");
  EXPECT_EQ(missingAfter.beforeIndex, absent);
  EXPECT_EQ(missingAfter.afterIndex, 0u);
}

TEST(BimModelCompareTests, KnownGuidDoesNotMakeSharedFallbackIdUnique) {
  const std::array before{
      BimModelCompareElement{.guid = "same", .sourceId = "#12"},
      BimModelCompareElement{.sourceId = "#12"},
  };
  const std::array after{
      BimModelCompareElement{.guid = "same", .sourceId = "#311"},
      BimModelCompareElement{.sourceId = "#12"},
  };
  const auto result = compareBimModels(before, after);

  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::AmbiguousIdentity,
                        "#12"));
}

using Triangle = std::array<glm::dvec3, 3>;

void addRectangle(std::vector<Triangle>& triangles, glm::dvec2 min,
                  glm::dvec2 max) {
  const glm::dvec3 a{min.x, min.y, 0.0};
  const glm::dvec3 b{max.x, min.y, 0.0};
  const glm::dvec3 c{max.x, max.y, 0.0};
  const glm::dvec3 d{min.x, max.y, 0.0};
  triangles.push_back({a, b, c});
  triangles.push_back({a, c, d});
}

BimModelCompareElement wall() {
  BimModelCompareElement element{
      .guid = "wall",
      .bounds = bounds({0.0f, 0.0f, 0.0f}, {4.0f, 3.0f, 0.0f}),
      .placementMeters = glm::dmat4(1.0),
      .shapeAvailable = true,
  };
  addRectangle(element.triangles, {0.0, 0.0}, {4.0, 3.0});
  return element;
}

glm::dmat4 rotatedAboutZ(double radians) {
  const double cosine = std::cos(radians);
  const double sine = std::sin(radians);
  glm::dmat4 transform(1.0);
  transform[0] = {cosine, sine, 0.0, 0.0};
  transform[1] = {-sine, cosine, 0.0, 0.0};
  return transform;
}

TEST(BimModelCompareTests, RigidPlacementChangesLeaveLocalWallShapeUnchanged) {
  const std::array before{wall()};
  auto after = before;
  after[0].placementMeters = rotatedAboutZ(0.4);
  (*after[0].placementMeters)[3] = {0.2, 1.6, 3.0, 1.0};
  after[0].bounds = bounds({-1.0f, 1.6f, 3.0f}, {4.0f, 6.0f, 3.0f});

  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 2u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedPlacement,
                        "wall"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedBounds,
                        "wall"));
}

TEST(BimModelCompareTests, LengthAndAngleTolerancesAreIndependent) {
  const std::array before{wall()};
  auto after = before;
  const BimModelCompareOptions options{.lengthToleranceMeters = 0.002,
                                       .angleToleranceRadians = 0.01};
  after[0].placementMeters = rotatedAboutZ(0.009);
  (*after[0].placementMeters)[3].x = 0.0019;
  EXPECT_TRUE(compareBimModels(before, after, options).changes.empty());

  after[0].placementMeters = rotatedAboutZ(0.011);
  EXPECT_TRUE(hasChange(compareBimModels(before, after, options).changes,
                        BimModelCompareChangeKind::ChangedPlacement, "wall"));

  after[0].placementMeters = rotatedAboutZ(0.009);
  (*after[0].placementMeters)[3].x = 0.0021;
  EXPECT_TRUE(hasChange(compareBimModels(before, after, options).changes,
                        BimModelCompareChangeKind::ChangedPlacement, "wall"));
}

TEST(BimModelCompareTests, WallOpeningChangesLocalShapeAtSameOuterBounds) {
  const std::array before{wall()};
  auto after = before;
  after[0].triangles.clear();
  addRectangle(after[0].triangles, {0.0, 0.0}, {4.0, 1.0});
  addRectangle(after[0].triangles, {0.0, 2.0}, {4.0, 3.0});
  addRectangle(after[0].triangles, {0.0, 1.0}, {1.0, 2.0});
  addRectangle(after[0].triangles, {3.0, 1.0}, {4.0, 2.0});

  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedShape,
                        "wall"));
}

TEST(BimModelCompareTests, LocalTriangleOrderWindingAndToleranceAreIndependent) {
  const std::array before{wall()};
  auto after = before;
  std::ranges::reverse(after[0].triangles);
  std::ranges::reverse(after[0].triangles[0]);
  after[0].triangles[0][0].z = 0.0009;
  EXPECT_TRUE(compareBimModels(before, after).changes.empty());

  after[0].triangles[0][0].z = 0.0011;
  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ChangedShape,
                        "wall"));
}

TEST(BimModelCompareTests, ReassignsCoincidentCandidatesToMatchEntireMultiset) {
  const auto offsetTriangle = [](double x, double y) -> Triangle {
    return {glm::dvec3(x, y, 0.0), glm::dvec3(x, y, 1.0),
            glm::dvec3(x + 1.0, y, 0.0)};
  };
  std::array before{wall()};
  before[0].triangles = {offsetTriangle(0.0, 0.001),
                         offsetTriangle(0.0005, 0.0)};
  auto after = before;
  after[0].triangles = {offsetTriangle(0.0, 0.0),
                        offsetTriangle(0.0009, 0.001)};

  EXPECT_TRUE(compareBimModels(before, after).changes.empty());
}

TEST(BimModelCompareTests, DenseTriangleMatchingRemainsBounded) {
  std::array before{wall()};
  const Triangle triangle{glm::dvec3(0.0, 0.0, 0.0),
                          glm::dvec3(1.0, 0.0, 0.0),
                          glm::dvec3(1.0, 1.0, 0.0)};
  before[0].triangles.assign(300, triangle);
  auto after = before;
  after[0].triangles.back()[1].x = 0.5; // Same bounds centre.

  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 1u);
  EXPECT_EQ(result.changes.front().kind, BimModelCompareChangeKind::ShapeUnavailable);
  EXPECT_EQ(result.changes.front().beforeValue, "Triangle matching limit reached");
}

TEST(BimModelCompareTests, ComparesOnlyNamedPropertiesInSelectedSet) {
  std::array before{wall()};
  before[0].properties = {{"Pset_WallCommon", "FireRating", "60 min"},
                          {"Pset_WallCommon", "LoadBearing", "True"},
                          {"Dimensions", "Reference", "2"}};
  auto after = before;
  after[0].properties = {{"Dimensions", "Reference", "3"},
                         {"Pset_WallCommon", "LoadBearing", "True"},
                         {"Pset_WallCommon", "FireRating", "120 min"}};

  const auto result = compareBimModels(
      before, after, {.propertySet = "Pset_WallCommon"});
  ASSERT_EQ(result.changes.size(), 1u);
  const auto& change = result.changes.front();
  EXPECT_EQ(change.kind, BimModelCompareChangeKind::ChangedProperty);
  EXPECT_EQ(change.propertySet, "Pset_WallCommon");
  EXPECT_EQ(change.propertyName, "FireRating");
  EXPECT_EQ(change.beforeValue, "60 min");
  EXPECT_EQ(change.afterValue, "120 min");
}

TEST(BimModelCompareTests, InsufficientOrInvalidGeometryStaysIndeterminate) {
  const std::array before{wall()};
  auto after = before;
  (*after[0].placementMeters)[0].x = -1.0;
  after[0].triangles[0][0].x = std::numeric_limits<double>::infinity();
  const auto result = compareBimModels(before, after);
  ASSERT_EQ(result.changes.size(), 2u);
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::PlacementUnavailable,
                        "wall"));
  EXPECT_TRUE(hasChange(result.changes, BimModelCompareChangeKind::ShapeUnavailable,
                        "wall"));
}

TEST(BimModelCompareTests, SemanticObjectsCanComparePropertiesAndPlacementWithoutAShape) {
  const std::array before{
      BimModelCompareElement{.guid = "storey",
                             .properties = {{"Pset", "Name", "First floor"}},
                             .expectsGeometry = false},
  };
  auto after = before;
  after[0].properties[0].value = "Second floor";
  const BimModelCompareOptions options{.reportUnavailableGeometry = true};
  const auto renamed = compareBimModels(before, after, options);
  ASSERT_EQ(renamed.changes.size(), 1u);
  EXPECT_EQ(renamed.changes.front().kind, BimModelCompareChangeKind::ChangedProperty);

  auto placedBefore = before;
  placedBefore[0].placementMeters = glm::dmat4(1.0);
  after[0].placementMeters = glm::dmat4(1.0);
  (*after[0].placementMeters)[3].y = 1.0;
  const auto placed = compareBimModels(placedBefore, after, options);
  ASSERT_EQ(placed.changes.size(), 2u);
  EXPECT_TRUE(hasChange(placed.changes, BimModelCompareChangeKind::ChangedPlacement,
                        "storey"));
}

TEST(BimModelCompareTests, MissingPlacementDoesNotTurnWorldMovementIntoChangedShape) {
  std::array before{wall()};
  before[0].placementMeters.reset();
  auto after = before;
  const auto unchanged = compareBimModels(before, after);
  ASSERT_EQ(unchanged.changes.size(), 1u);
  EXPECT_EQ(unchanged.changes.front().kind, BimModelCompareChangeKind::PlacementUnavailable);

  for (Triangle& triangle : after[0].triangles) {
    for (glm::dvec3& vertex : triangle) {
      vertex.x += 1.0;
    }
  }
  const auto moved = compareBimModels(before, after);
  ASSERT_EQ(moved.changes.size(), 2u);
  EXPECT_TRUE(hasChange(moved.changes, BimModelCompareChangeKind::ShapeUnavailable,
                        "wall"));
}

TEST(BimModelCompareTests, HonoursCancellationWithoutPublishingAComparison) {
  const std::array before{wall()};
  std::stop_source source;
  source.request_stop();
  EXPECT_THROW((void)compareBimModels(before, before, {}, source.get_token()),
               std::runtime_error);
}

} // namespace

#include "Container/renderer/bim/BimClearance.h"

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/vector_relational.hpp>
#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace container::renderer {
namespace {

BimHardClashElement Box(uint32_t id, uint8_t groups, glm::dvec3 min, glm::dvec3 max) {
  return {.objectIndex = id,
          .groups = groups,
          .vertices = {{min.x, min.y, min.z}, {max.x, min.y, min.z},
                       {max.x, max.y, min.z}, {min.x, max.y, min.z},
                       {min.x, min.y, max.z}, {max.x, min.y, max.z},
                       {max.x, max.y, max.z}, {min.x, max.y, max.z}},
          .triangles = {{0, 2, 1}, {0, 3, 2}, {4, 5, 6}, {4, 6, 7},
                        {0, 1, 5}, {0, 5, 4}, {1, 2, 6}, {1, 6, 5},
                        {2, 3, 7}, {2, 7, 6}, {3, 0, 4}, {3, 4, 7}}};
}

BimHardClashElement Tetrahedron(uint32_t id, uint8_t groups) {
  return {.objectIndex = id,
          .groups = groups,
          .vertices = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}},
          .triangles = {{0, 2, 1}, {0, 1, 3}, {0, 3, 2}, {1, 2, 3}}};
}

BimHardClashElement ReflectedTetrahedron(glm::dvec3 shift) {
  auto element = Tetrahedron(2, kBimHardClashGroupB);
  for (auto& point : element.vertices) {
    point = shift - point;
  }
  for (auto& face : element.triangles) {
    std::swap(face[1], face[2]);
  }
  return element;
}

TEST(BimHardClash, MeasuresPenetrationAndFramesBothElements) {
  const auto first = Box(5, kBimHardClashGroupA, {0, 0, 0}, {2, 2, 2});
  const auto second = Box(2, kBimHardClashGroupB, {1, 0, 0}, {3, 2, 2});
  const auto third = Box(9, kBimHardClashGroupA, {2.1, 0, 0}, {2.9, 2, 2});
  const auto result = FindBimHardClashes(std::array{first, second, third});
  EXPECT_EQ(result.checkedPairs, 2u);
  EXPECT_TRUE(result.skipped.empty());
  EXPECT_TRUE(result.failedPairs.empty());
  ASSERT_EQ(result.hits.size(), 2u);
  const auto& hit = result.hits[0];
  EXPECT_EQ(hit.firstObjectIndex, 2u);
  EXPECT_EQ(hit.secondObjectIndex, 5u);
  EXPECT_DOUBLE_EQ(hit.volume, 4.0);
  EXPECT_EQ(hit.position, (glm::dvec3{1.5, 1, 1}));
  EXPECT_EQ(hit.boundsMin, (glm::dvec3{0, 0, 0}));
  EXPECT_EQ(hit.boundsMax, (glm::dvec3{3, 2, 2}));
  EXPECT_EQ(result.hits[1].secondObjectIndex, 9u);
}

TEST(BimHardClash, CountsEachGroupOverlapPairOnceAndHandlesContainment) {
  constexpr uint8_t both = kBimHardClashGroupA | kBimHardClashGroupB;
  const glm::dvec3 origin{1e9, -1e9, 1e9};
  const auto first = Box(5, both, origin, origin + 5.0);
  const auto second = Box(2, both, origin + 2.0, origin + 3.0);
  const auto result = FindBimHardClashes(std::array{first, second});
  EXPECT_EQ(result.checkedPairs, 1u);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_DOUBLE_EQ(result.hits[0].volume, 1.0);
  EXPECT_EQ(result.hits[0].position, origin + 2.5);
}

TEST(BimHardClash, IgnoresTouchingCoplanarSlantedFaces) {
  const auto first = Tetrahedron(1, kBimHardClashGroupA);
  const auto second = ReflectedTetrahedron({0.5, 0.75, 0.75});
  const auto result = FindBimHardClashes(std::array{first, second});
  EXPECT_EQ(result.checkedPairs, 1u);
  EXPECT_TRUE(result.hits.empty());
  EXPECT_TRUE(result.failedPairs.empty());
  EXPECT_TRUE(result.skipped.empty());
}

TEST(BimHardClash, IgnoresDisjointSolidsEvenWhenTheirBoundsOverlap) {
  const auto first = Tetrahedron(1, kBimHardClashGroupA);
  const auto second = ReflectedTetrahedron({1, 1, 1});
  const auto result = FindBimHardClashes(std::array{first, second});
  EXPECT_EQ(result.checkedPairs, 1u);
  EXPECT_TRUE(result.hits.empty());
  EXPECT_TRUE(result.failedPairs.empty());
}

TEST(BimHardClash, ExcludesBoundsTouchAndSameGroup) {
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {1, 1, 1});
  const auto sameGroup = Box(2, kBimHardClashGroupA, {0.5, 0, 0}, {1, 1, 1});
  const auto touching = Box(3, kBimHardClashGroupB, {1, 0, 0}, {2, 1, 1});
  const auto result = FindBimHardClashes(std::array{first, sameGroup, touching});
  EXPECT_EQ(result.checkedPairs, 0u);
  EXPECT_TRUE(result.hits.empty());
}

TEST(BimHardClash, ReportsSmallPositiveOverlaps) {
  constexpr double depth = 1e-7;
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {1, 1, 1});
  const auto second = Box(2, kBimHardClashGroupB, {1 - depth, 0, 0}, {2, 1, 1});
  const auto result = FindBimHardClashes(std::array{first, second});
  EXPECT_EQ(result.checkedPairs, 1u);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_NEAR(result.hits[0].volume, depth, 1e-14);
}

TEST(BimHardClash, ReadsWeldedSeamsAndReportsOpenOrInvalidInputs) {
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {2, 2, 2});
  auto split = Box(2, kBimHardClashGroupB, {1, 0, 0}, {3, 2, 2});
  const auto originalVertices = std::move(split.vertices);
  split.vertices.clear();
  for (auto& triangle : split.triangles) {
    for (auto& index : triangle) {
      split.vertices.push_back(originalVertices[index]);
      index = static_cast<uint32_t>(split.vertices.size() - 1);
    }
  }
  auto open = split;
  open.objectIndex = 3;
  open.triangles.pop_back();
  auto invalid = split;
  invalid.objectIndex = 4;
  invalid.vertices[0].x = std::numeric_limits<double>::infinity();
  const auto result = FindBimHardClashes(std::array{first, split, open, invalid});
  EXPECT_EQ(result.checkedPairs, 1u);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_DOUBLE_EQ(result.hits[0].volume, 4.0);
  ASSERT_EQ(result.skipped.size(), 2u);
  EXPECT_EQ(result.skipped[0].objectIndex, 3u);
  EXPECT_EQ(result.skipped[1].objectIndex, 4u);
  EXPECT_TRUE(result.failedPairs.empty());
}

TEST(BimHardClash, ReportsGeometryAndPairLimits) {
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {2, 2, 2});
  const auto second = Box(2, kBimHardClashGroupB, {1, 0, 0}, {3, 2, 2});
  auto third = second;
  third.objectIndex = 3;
  BimHardClashLimits limits;
  limits.maxBooleanPairs = 1;
  auto result = FindBimHardClashes(std::array{third, second, first}, {}, limits);
  EXPECT_TRUE(result.pairLimitReached);
  EXPECT_EQ(result.checkedPairs, 1u);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_EQ(result.hits[0].secondObjectIndex, 2u);
  limits.maxTriangles = 24;
  result = FindBimHardClashes(std::array{third, second, first}, {}, limits);
  EXPECT_FALSE(result.pairLimitReached);
  ASSERT_EQ(result.skipped.size(), 1u);
  EXPECT_EQ(result.skipped[0].objectIndex, 3u);
}

TEST(BimHardClash, SameGroupOverlapsDoNotConsumeCandidateLimit) {
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {2, 2, 2});
  const auto second = Box(2, kBimHardClashGroupA, {0.5, 0, 0}, {1.5, 1, 1});
  const auto third = Box(3, kBimHardClashGroupB, {1.75, 0, 0}, {3, 2, 2});
  BimHardClashLimits limits;
  limits.maxCandidateTests = 1;
  const auto result = FindBimHardClashes(std::array{first, second, third}, {}, limits);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_EQ(result.hits[0].secondObjectIndex, 3u);
  EXPECT_FALSE(result.pairLimitReached);
}

TEST(BimHardClash, PreservesSnapshotSkipReasons) {
  const std::array elements{
      BimHardClashElement{.objectIndex = 4,
                          .groups = kBimHardClashGroupB,
                          .unavailableReason = "No source triangle geometry"}};
  const auto result = FindBimHardClashes(elements);
  ASSERT_EQ(result.skipped.size(), 1u);
  EXPECT_EQ(result.skipped[0].objectIndex, 4u);
  EXPECT_EQ(result.skipped[0].reason, elements[0].unavailableReason);
  EXPECT_EQ(result.checkedPairs, 0u);
  EXPECT_TRUE(result.failedPairs.empty());
}

TEST(BimHardClash, RejectsAmbiguousSnapshotsAndStopsCancelledRuns) {
  const auto first = Box(1, kBimHardClashGroupA, {0, 0, 0}, {2, 2, 2});
  const std::array duplicate{first, first};
  EXPECT_THROW((void)FindBimHardClashes(duplicate), std::invalid_argument);
  std::stop_source stop;
  stop.request_stop();
  const auto result = FindBimHardClashes(duplicate, stop.get_token());
  EXPECT_TRUE(result.cancelled);
  EXPECT_TRUE(result.hits.empty());
  EXPECT_TRUE(result.skipped.empty());
  EXPECT_TRUE(result.failedPairs.empty());
  EXPECT_EQ(result.checkedPairs, 0u);
}

BimHardClashElement Sheet(uint32_t id, uint8_t groups, std::array<glm::dvec3, 3> triangle) {
  return {.objectIndex = id, .groups = groups,
          .vertices = {triangle[0], triangle[1], triangle[2]}, .triangles = {{0, 1, 2}}};
}

constexpr std::array<glm::dvec3, 3> kSheet{{{-3, -3, 0}, {3, -3, 0}, {0, 3, 0}}};

BimHardClashElement ParallelSheet(double height) {
  auto sheet = Sheet(2, kBimHardClashGroupB, kSheet);
  for (auto& point : sheet.vertices) point.z += height;
  return sheet;
}

TEST(BimClearance, MeasuresParallelGapsAndUsesAStrictToleranceBand) {
  const auto base = Sheet(1, kBimHardClashGroupA, kSheet);
  constexpr double threshold = 0.25, tolerance = 0.0078125;
  constexpr double limit = threshold - tolerance, increment = 1.0 / 65536.0;
  auto below = FindBimClearanceViolations(std::array{base, ParallelSheet(limit - increment)}, threshold, tolerance);
  ASSERT_EQ(below.hits.size(), 1u);
  ASSERT_TRUE(below.hits[0].clearance);
  const auto& gap = *below.hits[0].clearance;
  EXPECT_EQ(gap.relation, BimClearanceRelation::Gap);
  EXPECT_DOUBLE_EQ(gap.distance, limit - increment);
  EXPECT_EQ(gap.first.z, 0.0);
  EXPECT_DOUBLE_EQ(gap.second.z, limit - increment);
  EXPECT_NEAR(glm::length(gap.second - gap.first), gap.distance, 1e-12);
  for (double height : {limit, limit + increment, threshold})
    EXPECT_TRUE(FindBimClearanceViolations(std::array{base, ParallelSheet(height)}, threshold, tolerance).hits.empty());
  EXPECT_TRUE(FindBimClearanceViolations(std::array{base, ParallelSheet(threshold)}, threshold, 0.0).hits.empty());
}

TEST(BimClearance, PreservesTheGapBetweenNonparallelSurfacesAfterRotationAndLargePlacement) {
  auto base = Sheet(1, kBimHardClashGroupA, kSheet);
  auto slope = Sheet(2, kBimHardClashGroupB, {{{-.5, -.5, .125}, {.5, -.5, .125}, {0, .5, 1.125}}});
  const auto rotation = [](const glm::dvec3& point) {
    return glm::dvec3{point.x, 0.8 * point.y - 0.6 * point.z, 0.6 * point.y + 0.8 * point.z};
  };
  for (auto* surface : {&base, &slope})
    for (auto& vertex : surface->vertices) vertex = rotation(vertex) + glm::dvec3{1e9, -2e9, 1e9};
  const auto result = FindBimClearanceViolations(std::array{slope, base}, .18, 1e-6);
  ASSERT_EQ(result.hits.size(), 1u);
  ASSERT_TRUE(result.hits[0].clearance);
  const auto& gap = *result.hits[0].clearance;
  EXPECT_NEAR(gap.distance, .125, 3e-7);
  EXPECT_NEAR(glm::length(gap.second - gap.first), gap.distance, 3e-7);
  EXPECT_LT(glm::length((gap.second - gap.first) - rotation({0, 0, .125})), 4e-7);
  EXPECT_EQ(result.hits[0].firstObjectIndex, 1u);
  EXPECT_EQ(result.hits[0].secondObjectIndex, 2u);
}

TEST(BimClearance, OpenSurfacesCrossAndNearTouchAsContact) {
  const auto base = Sheet(1, kBimHardClashGroupA, kSheet);
  const auto crossing = Sheet(2, kBimHardClashGroupB, {{{-.5, 0, -1}, {.5, 0, 1}, {.5, 0, -1}}});
  for (const auto& surface : {crossing, ParallelSheet(0.0), ParallelSheet(.001)}) {
    const auto result = FindBimClearanceViolations(std::array{base, surface}, .1, .002);
    ASSERT_EQ(result.hits.size(), 1u);
    ASSERT_TRUE(result.hits[0].clearance);
    const auto& gap = *result.hits[0].clearance;
    EXPECT_EQ(gap.relation, BimClearanceRelation::Contact);
    EXPECT_DOUBLE_EQ(gap.distance, 0.0);
    EXPECT_DOUBLE_EQ(result.hits[0].volume, 0.0);
    EXPECT_EQ(result.booleanPairs, 0u);
    EXPECT_TRUE(result.skipped.empty());
  }
}

TEST(BimClearance, MeasuresExactInteriorWitnessesForContainmentBeyondSearchDistance) {
  const glm::dvec3 origin{1e9, -1e9, 1e9};
  constexpr auto both = kBimHardClashGroupA | kBimHardClashGroupB;
  const auto outer = Box(7, both, origin, origin + 8.0);
  const auto inner = Box(3, both, origin + 2.0, origin + 4.0);
  const auto result = FindBimClearanceViolations(std::array{outer, inner}, .1, .001);
  ASSERT_EQ(result.hits.size(), 1u);
  ASSERT_TRUE(result.hits[0].clearance);
  const auto& hit = result.hits[0];
  const auto& gap = *hit.clearance;
  EXPECT_EQ(hit.firstObjectIndex, 3u);
  EXPECT_EQ(hit.secondObjectIndex, 7u);
  EXPECT_DOUBLE_EQ(hit.volume, 8.0);
  EXPECT_EQ(hit.position, origin + 3.0);
  EXPECT_EQ(gap.relation, BimClearanceRelation::Penetration);
  EXPECT_DOUBLE_EQ(gap.distance, 0.0);
  EXPECT_NEAR(glm::length(gap.second - gap.first), 2.0, 1e-8);
  EXPECT_TRUE(glm::all(glm::greaterThanEqual(gap.first, origin + 2.0)));
  EXPECT_EQ(result.candidatePairs, 1u);
  EXPECT_EQ(result.booleanPairs, 1u);
}

TEST(BimClearance, DistinguishesClosedTouchFromPositiveIntersection) {
  const auto base = Box(1, kBimHardClashGroupA, {0, 0, 0}, {1, 1, 1});
  const auto touching = Box(2, kBimHardClashGroupB, {1, 0, 0}, {2, 1, 1});
  const auto crossing = Box(3, kBimHardClashGroupB, {.5, .5, .5}, {1.5, 1.5, 1.5});
  const auto result = FindBimClearanceViolations(std::array{base, touching, crossing}, .1, .001);
  ASSERT_EQ(result.hits.size(), 2u);
  ASSERT_TRUE(result.hits.front().clearance);
  ASSERT_TRUE(result.hits.back().clearance);
  EXPECT_EQ(result.hits.front().clearance->relation, BimClearanceRelation::Contact);
  EXPECT_DOUBLE_EQ(result.hits.front().volume, 0.0);
  EXPECT_EQ(result.hits.back().clearance->relation, BimClearanceRelation::Penetration);
  EXPECT_DOUBLE_EQ(result.hits.back().volume, .125);
  EXPECT_EQ(result.booleanPairs, 1u);
}

TEST(BimClearance, RejectsOverlappingAabbFalsePositiveAndFindsExactTetrahedronGap) {
  const auto first = Tetrahedron(1, kBimHardClashGroupA);
  const auto second = ReflectedTetrahedron({1, 1, 1});
  const auto noViolation = FindBimClearanceViolations(std::array{first, second}, .5, .001);
  EXPECT_TRUE(noViolation.hits.empty());
  EXPECT_EQ(noViolation.candidatePairs, 1u);
  EXPECT_EQ(noViolation.checkedPairs, 1u);
  EXPECT_TRUE(noViolation.failedPairs.empty());
  const auto violation = FindBimClearanceViolations(std::array{first, second}, .65, .001);
  ASSERT_EQ(violation.hits.size(), 1u);
  ASSERT_TRUE(violation.hits[0].clearance);
  EXPECT_EQ(violation.hits[0].clearance->relation, BimClearanceRelation::Gap);
  EXPECT_NEAR(violation.hits[0].clearance->distance, 1.0 / std::sqrt(3.0), 1e-12);
}

TEST(BimClearance, ReportsUnavailableGeometryAndBoundsWorkWithoutPartialWitnesses) {
  const auto base = Sheet(1, kBimHardClashGroupA, kSheet);
  const auto near = ParallelSheet(.125);
  auto duplicate = near;
  duplicate.objectIndex = 3;
  auto damaged = duplicate;
  damaged.objectIndex = 4;
  damaged.triangles[0][0] = 9;
  const BimHardClashElement unavailable{.objectIndex = 5, .groups = kBimHardClashGroupB,
                                       .unavailableReason = "No source face geometry"};
  BimHardClashLimits limits;
  limits.maxCandidateTests = 1;
  auto result = FindBimClearanceViolations(std::array{base, near, duplicate, damaged, unavailable}, .2, .001, {}, limits);
  EXPECT_TRUE(result.pairLimitReached);
  ASSERT_EQ(result.skipped.size(), 2u);
  EXPECT_EQ(result.skipped[0].objectIndex, 4u);
  EXPECT_EQ(result.skipped[1].reason, unavailable.unavailableReason);
  ASSERT_EQ(result.hits.size(), 1u);
  EXPECT_DOUBLE_EQ(result.hits[0].clearance->distance, .125);

  limits.maxClearanceTriangleTests = 0;
  result = FindBimClearanceViolations(std::array{base, near}, .2, .001, {}, limits);
  EXPECT_TRUE(result.pairLimitReached);
  EXPECT_TRUE(result.hits.empty());
  EXPECT_EQ(result.checkedPairs, 0u);
  EXPECT_THROW((void)FindBimClearanceViolations(std::array{base, base}, .2, .001), std::invalid_argument);
  EXPECT_THROW((void)FindBimClearanceViolations(std::array{base, near}, .2, -1), std::invalid_argument);
  std::stop_source stop;
  stop.request_stop();
  result = FindBimClearanceViolations(std::array{base, near}, .2, .001, stop.get_token());
  EXPECT_TRUE(result.cancelled);
  EXPECT_TRUE(result.hits.empty());
  EXPECT_TRUE(result.skipped.empty());
  EXPECT_EQ(result.candidateTests, 0u);
}

TEST(BimClearance, BenchmarksGroupedBroadPhaseOnOverlappingSweepIntervals) {
  constexpr uint32_t count = 1024;
  std::vector<BimHardClashElement> elements;
  elements.reserve(count * 2);
  for (uint32_t index = 0; index < count; ++index) {
    const double y = 4.0 * index;
    elements.push_back(Sheet(2 * index, kBimHardClashGroupA, {{{0, y, 0}, {10, y, 0}, {0, y, 1}}}));
    elements.push_back(Sheet(2 * index + 1, kBimHardClashGroupB,
        {{{0, y + .125, 0}, {10, y + .125, 0}, {0, y + .125, 1}}}));
  }
  const auto start = std::chrono::steady_clock::now();
  const auto result = FindBimClearanceViolations(elements, .2, .001);
  const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  RecordProperty("elements", count * 2);
  RecordProperty("brute_force_pairs", count * count);
  RecordProperty("candidate_tests", static_cast<int>(result.candidateTests));
  RecordProperty("candidate_pairs", static_cast<int>(result.candidatePairs));
  RecordProperty("triangle_tests", static_cast<int>(result.triangleTests));
  RecordProperty("bounds_tests", static_cast<int>(result.clearanceBvhTests));
  RecordProperty("elapsed_ms", std::to_string(elapsed));
  EXPECT_FALSE(result.pairLimitReached);
  EXPECT_TRUE(result.failedPairs.empty());
  EXPECT_EQ(result.hits.size(), count);
  EXPECT_EQ(result.checkedPairs, count);
  EXPECT_EQ(result.candidatePairs, count);
  EXPECT_LT(result.candidateTests, count * 8u);
  EXPECT_EQ(result.triangleTests, count);
  EXPECT_EQ(result.booleanPairs, 0u);
}


} // namespace
} // namespace container::renderer

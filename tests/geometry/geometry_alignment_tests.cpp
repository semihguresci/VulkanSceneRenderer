#include "Container/scene/GeometryAlignment.h"

#include <glm/geometric.hpp>
#include <glm/matrix.hpp>

#include <gtest/gtest.h>

#include <limits>
#include <utility>

namespace container::scene {
namespace {

GeometryAlignmentFeature Edge(glm::dvec3 first, glm::dvec3 second) {
  return {.anchor = first, .worldEdge = std::array{first, second}};
}

void ExpectPoint(glm::dvec3 actual, glm::dvec3 expected, double tolerance = 1e-12) {
  EXPECT_NEAR(glm::length(actual - expected), 0.0, tolerance);
}

glm::dvec3 ApplyToPoint(const GeometryAlignmentResult &result, glm::dvec3 point) {
  return result.targetAnchor + result.rotation * (point - result.movingAnchor);
}

TEST(GeometryAlignment, PointTranslationKeepsTheBasisAndIgnoresOrientationAndOffset) {
  const GeometryAlignmentFeature moving{.anchor = {1e12 + 0.125, -2e12 + 0.25, 3e12 + 1.0}};
  const GeometryAlignmentFeature fixed{.anchor = {1e12 + 0.5, -2e12 - 0.5, 3e12 - 1.0}};
  const auto result = SolveGeometryAlignment(GeometryAlignmentMode::Point, moving, fixed, true, 0.005);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->rotation, glm::dmat3(1.0));
  EXPECT_EQ(result->movingAnchor, moving.anchor);
  EXPECT_EQ(result->targetAnchor, fixed.anchor);
  EXPECT_EQ(result->fixedAxis, glm::dvec3(0.0));
  EXPECT_EQ(ApplyToPoint(*result, moving.anchor + glm::dvec3(0.125, 0.5, 1.0)),
            fixed.anchor + glm::dvec3(0.125, 0.5, 1.0));
}

TEST(GeometryAlignment, DirectedEdgeKeepsShortestRollAndDoesNotReverseOffset) {
  auto moving = Edge({1, 2, 3}, {5, 2, 3});
  moving.anchor = {2, 2, 3};
  auto fixed = Edge({-3, 1, -2}, {-3, 7, -2});
  fixed.anchor = {-3, 3, -2};
  const auto aligned = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, fixed, false, 0.005);
  ASSERT_TRUE(aligned);
  ExpectPoint(aligned->fixedAxis, {0, 1, 0});
  ExpectPoint(aligned->targetAnchor, {-3, 3.005, -2});
  ExpectPoint(aligned->rotation * glm::dvec3(1, 0, 0), {0, 1, 0});
  ExpectPoint(aligned->rotation * glm::dvec3(0, 0, 1), {0, 0, 1});
  ExpectPoint(ApplyToPoint(*aligned, moving.anchor), aligned->targetAnchor);
  EXPECT_NEAR(glm::determinant(aligned->rotation), 1.0, 1e-12);

  const auto reversed = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, fixed, true, 0.005);
  ASSERT_TRUE(reversed);
  ExpectPoint(reversed->rotation * glm::dvec3(1, 0, 0), {0, -1, 0});
  EXPECT_EQ(reversed->targetAnchor, aligned->targetAnchor);

  std::swap((*moving.worldEdge)[0], (*moving.worldEdge)[1]);
  std::swap((*fixed.worldEdge)[0], (*fixed.worldEdge)[1]);
  const auto oppositeFacet = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, fixed, false, 0.005);
  ASSERT_TRUE(oppositeFacet);
  EXPECT_EQ(oppositeFacet->rotation, aligned->rotation);
  EXPECT_EQ(oppositeFacet->targetAnchor, aligned->targetAnchor);
}

TEST(GeometryAlignment, FacetsAlignFlushAndAtSignedFiveMillimetreGaps) {
  const auto base = glm::dvec3(7, -3, 2);
  const auto fixedTangent = glm::dvec3(0, 0.8, -0.6);
  const auto fixedNormal = glm::dvec3(0, 0.6, 0.8);
  const GeometryAlignmentFeature moving{.anchor = {0.8, 0.6, 0},
      .worldFace = std::array{glm::dvec3(0, 0, 0), glm::dvec3(3, 0, 0), glm::dvec3(0, 2, 0)}};
  const GeometryAlignmentFeature fixed{.anchor = base + 1.0 * fixedTangent + glm::dvec3(0.5, 0, 0),
      .worldFace = std::array{base, base + glm::dvec3(2, 0, 0), base + 3.0 * fixedTangent}};
  for (const bool reverse : {false, true}) {
    for (const double offset : {0.0, 0.005, -0.005}) {
      const auto result = SolveGeometryAlignment(GeometryAlignmentMode::Face, moving, fixed, reverse, offset);
      ASSERT_TRUE(result);
      ExpectPoint(result->fixedAxis, fixedNormal);
      const auto movedAnchor = ApplyToPoint(*result, moving.anchor);
      ExpectPoint(movedAnchor, fixed.anchor + offset * fixedNormal);
      const auto a = ApplyToPoint(*result, (*moving.worldFace)[0]);
      const auto b = ApplyToPoint(*result, (*moving.worldFace)[1]);
      const auto c = ApplyToPoint(*result, (*moving.worldFace)[2]);
      const auto movedNormal = glm::normalize(glm::cross(b - a, c - a));
      ExpectPoint(movedNormal, reverse ? -fixedNormal : fixedNormal);
      EXPECT_NEAR(glm::dot(a - fixed.anchor, fixedNormal), offset, 1e-12);
      EXPECT_NEAR(glm::length(b - a), 3.0, 1e-12);
      EXPECT_NEAR(glm::length(c - a), 2.0, 1e-12);
    }
  }
}

TEST(GeometryAlignment, HalfTurnUsesAStablePerpendicularWorldBasis) {
  const auto moving = Edge(glm::dvec3(0.0), {1, 0, 0});
  const auto fixed = Edge(glm::dvec3(0.0), {-1, 0, 0});
  const auto result = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, fixed, true);
  ASSERT_TRUE(result);
  ExpectPoint(result->rotation[0], {-1, 0, 0});
  ExpectPoint(result->rotation[1], {0, -1, 0});
  ExpectPoint(result->rotation[2], {0, 0, 1});
  EXPECT_NEAR(glm::determinant(result->rotation), 1.0, 1e-12);
  const auto alreadyParallel = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, moving);
  ASSERT_TRUE(alreadyParallel);
  EXPECT_EQ(alreadyParallel->rotation, glm::dmat3(1.0));
}

TEST(GeometryAlignment, NearParallelAndNearOppositeTurnsKeepTheirResolvedDirection) {
  const auto moving = Edge(glm::dvec3(0.0), {1e200, 0, 0});
  for (const double sign : {1.0, -1.0}) {
    const auto fixed = Edge(glm::dvec3(0.0), {sign * 1e200, 1e192, 0.0});
    const auto result = SolveGeometryAlignment(GeometryAlignmentMode::Edge, moving, fixed, sign < 0.0);
    ASSERT_TRUE(result);
    ExpectPoint(result->rotation * glm::dvec3(1, 0, 0), glm::normalize(glm::dvec3(sign, 1e-8, 0)));
  }
}

TEST(GeometryAlignment, RejectsMissingDegenerateAndNonfiniteRequiredInputs) {
  const auto edge = Edge(glm::dvec3(0.0), {1, 0, 0});
  const auto face = GeometryAlignmentFeature{.worldFace =
      std::array{glm::dvec3(0.0), glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0)}};
  const auto almostCollinear = GeometryAlignmentFeature{.worldFace =
      std::array{glm::dvec3(0.0), glm::dvec3(1, 0, 0), glm::dvec3(2, 1e-16, 0)}};
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Edge, edge, {}));
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Edge, edge, Edge(glm::dvec3(1.0), glm::dvec3(1.0))));
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Face, face, almostCollinear));
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Face, face, edge));
  const double infinity = std::numeric_limits<double>::infinity();
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Edge, edge, edge, false, infinity));
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Edge, edge, Edge(glm::dvec3(0.0), {infinity, 0, 0})));
  auto invalid = face;
  invalid.anchor.y = std::numeric_limits<double>::quiet_NaN();
  EXPECT_FALSE(SolveGeometryAlignment(GeometryAlignmentMode::Point, face, invalid));
}

} // namespace
} // namespace container::scene

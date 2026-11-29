#include "Container/renderer/bim/MeasurementPlanarArea.h"

#include <gtest/gtest.h>
#include <glm/geometric.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace container::renderer {
namespace {

using Ring = std::array<glm::dvec3, 4>;
using Loop = std::span<const glm::dvec3>;

Ring Square(double minX, double minY, double maxX, double maxY, double z = 0.0) {
  return {{{minX, minY, z}, {maxX, minY, z}, {maxX, maxY, z}, {minX, maxY, z}}};
}

double FillArea(const PlanarAreaResult &result) {
  double area = 0.0;
  for (const auto &triangle : result.fillTriangles) {
    area += glm::length(glm::cross(triangle[1] - triangle[0], triangle[2] - triangle[0])) * 0.5;
  }
  return area;
}

TEST(MeasurementPlanarArea, FourByThreeOutlineWithOneMetreHoleMeasuresEleven) {
  const auto outer = Square(0, 0, 4, 3);
  const auto hole = Square(1, 1, 2, 2);
  const auto result = CalculateMeasurementPlanarArea(std::array{Loop{outer}, Loop{hole}});
  ASSERT_EQ(result.error, PlanarAreaError::None);
  EXPECT_NEAR(result.area, 11.0, 1e-12);
  EXPECT_NEAR(result.perimeter, 18.0, 1e-12);
  ASSERT_EQ(result.loopLengths.size(), 2u);
  EXPECT_NEAR(result.loopLengths[0], 14.0, 1e-12);
  EXPECT_NEAR(result.loopLengths[1], 4.0, 1e-12);
  EXPECT_NEAR(FillArea(result), 11.0, 1e-12);
  EXPECT_EQ(result.planarLoops.size(), 2u);
  EXPECT_FALSE(result.fillTriangles.empty());
  for (const auto &triangle : result.fillTriangles) {
    const glm::dvec3 center = (triangle[0] + triangle[1] + triangle[2]) / 3.0;
    EXPECT_FALSE(center.x > 1.0 && center.x < 2.0 && center.y > 1.0 && center.y < 2.0);
  }
}

TEST(MeasurementPlanarArea, ConcaveOutlineAndTwoHolesAreIndependentOfWinding) {
  const std::array outer{glm::dvec3(0, 0, 0), glm::dvec3(6, 0, 0), glm::dvec3(6, 2, 0),
                         glm::dvec3(2, 2, 0), glm::dvec3(2, 5, 0), glm::dvec3(0, 5, 0)};
  auto firstHole = Square(0.5, 2.5, 1.5, 3.5);
  auto secondHole = Square(4, 0.5, 5, 1.5);
  std::ranges::reverse(firstHole);
  const auto forward = CalculateMeasurementPlanarArea(
      std::array{Loop{outer}, Loop{firstHole}, Loop{secondHole}});
  auto reversedOuter = outer;
  std::ranges::reverse(reversedOuter);
  std::ranges::reverse(secondHole);
  const auto reversed = CalculateMeasurementPlanarArea(
      std::array{Loop{reversedOuter}, Loop{secondHole}, Loop{firstHole}});
  ASSERT_EQ(forward.error, PlanarAreaError::None);
  ASSERT_EQ(reversed.error, PlanarAreaError::None);
  EXPECT_NEAR(forward.area, 16.0, 1e-12);
  EXPECT_NEAR(reversed.area, forward.area, 1e-12);
  EXPECT_NEAR(forward.perimeter, 30.0, 1e-12);
  EXPECT_NEAR(reversed.perimeter, forward.perimeter, 1e-12);
  EXPECT_NEAR(FillArea(forward), 16.0, 1e-12);
  EXPECT_NEAR(FillArea(reversed), 16.0, 1e-12);
}

TEST(MeasurementPlanarArea, TiltedPlaneRetainsSmallShapeAtLargeOrigin) {
  const glm::dvec3 origin(1e9, -2e9, 3e9);
  const glm::dvec3 a(2.0, 0.0, 0.0);
  const glm::dvec3 b(0.0, 3.0, 4.0);
  const Ring tilted{origin, origin + a, origin + a + b, origin + b};
  const auto result = CalculateMeasurementPlanarArea(std::array{Loop{tilted}});
  ASSERT_EQ(result.error, PlanarAreaError::None);
  EXPECT_NEAR(result.area, 10.0, 1e-12);
  EXPECT_NEAR(result.perimeter, 14.0, 1e-12);
  EXPECT_NEAR(FillArea(result), 10.0, 1e-8);
  EXPECT_NEAR(result.closureTolerance, std::sqrt(29.0) * 1e-9, 1e-18);
  EXPECT_NEAR(result.coplanarityTolerance, std::sqrt(29.0) * 1e-6, 1e-18);
}

TEST(MeasurementPlanarArea, AsDrawnAcceptsTiltedFloatAuthoredQuad) {
  const glm::dvec3 origin(7.1, -3.4, 10.8);
  const glm::dvec3 x = glm::normalize(glm::dvec3(1.0, 2.0, 3.0));
  const glm::dvec3 y = glm::normalize(glm::cross(x, glm::dvec3(0.2, 0.3, 1.0)));
  Ring quad{origin, origin + 3.0 * x, origin + 3.0 * x + 2.0 * y, origin + 2.0 * y};
  for (auto &point : quad) {
    point = glm::dvec3(glm::vec3(point));
  }
  const auto normal = glm::normalize(glm::cross(quad[1] - quad[0], quad[3] - quad[0]));
  EXPECT_GT(std::abs(glm::dot(quad[2] - quad[0], normal)), std::sqrt(13.0) * 1e-8);
  const auto result = CalculateMeasurementPlanarArea(std::array{Loop{quad}});
  ASSERT_EQ(result.error, PlanarAreaError::None);
  EXPECT_NEAR(result.area, 6.0, 1e-5);
  EXPECT_NEAR(result.perimeter, 10.0, 1e-5);
  EXPECT_NEAR(FillArea(result), 6.0, 1e-5);
}

TEST(MeasurementPlanarArea, OffPlaneHoleRequiresExplicitProjection) {
  const auto outer = Square(0, 0, 4, 3, 2.0);
  const auto hole = Square(1, 1, 2, 2, 2.0001);
  const std::array loops{Loop{outer}, Loop{hole}};
  const auto invalid = CalculateMeasurementPlanarArea(loops);
  EXPECT_EQ(invalid.error, PlanarAreaError::OffPlane);
  EXPECT_EQ(invalid.offendingLoop, 1u);
  EXPECT_EQ(invalid.offendingVertex, 0u);
  EXPECT_DOUBLE_EQ(invalid.area, 0.0);
  EXPECT_TRUE(invalid.fillTriangles.empty());

  const auto projected = CalculateMeasurementPlanarArea(loops, MeasurementAreaPlane::XY);
  ASSERT_EQ(projected.error, PlanarAreaError::None);
  EXPECT_NEAR(projected.area, 11.0, 1e-12);
  EXPECT_DOUBLE_EQ(projected.coplanarityTolerance, 0.0);
  ASSERT_EQ(projected.planarLoops.size(), 2u);
  EXPECT_TRUE(std::ranges::all_of(projected.planarLoops[1], [](glm::dvec3 point) {
    return point.z == 2.0;
  }));
}

TEST(MeasurementPlanarArea, NamedWorldPlanesPassThroughFirstOuterVertex) {
  const Ring xz{{{1, 4, 2}, {5, 8, 2}, {5, 7, 5}, {1, 6, 5}}};
  const Ring yz{{{2, 1, 4}, {3, 5, 4}, {4, 5, 7}, {5, 1, 7}}};
  const auto first = CalculateMeasurementPlanarArea(std::array{Loop{xz}}, MeasurementAreaPlane::XZ);
  const auto second = CalculateMeasurementPlanarArea(std::array{Loop{yz}}, MeasurementAreaPlane::YZ);
  ASSERT_EQ(first.error, PlanarAreaError::None);
  ASSERT_EQ(second.error, PlanarAreaError::None);
  EXPECT_NEAR(first.area, 12.0, 1e-12);
  EXPECT_NEAR(second.area, 12.0, 1e-12);
  EXPECT_NEAR(first.perimeter, 14.0, 1e-12);
  EXPECT_NEAR(second.perimeter, 14.0, 1e-12);
  EXPECT_TRUE(std::ranges::all_of(first.planarLoops.front(), [](glm::dvec3 p) { return p.y == 4.0; }));
  EXPECT_TRUE(std::ranges::all_of(second.planarLoops.front(), [](glm::dvec3 p) { return p.x == 2.0; }));
}

TEST(MeasurementPlanarArea, ClosesImplicitlyAndRemovesOneNearDuplicateFinalVertex) {
  const double near = 2e-9;  // Less than the 5e-9 tolerance of a 3–4–5 extent.
  const std::array outlined{glm::dvec3(0, 0, 0), glm::dvec3(4, 0, 0), glm::dvec3(4, 3, 0),
                            glm::dvec3(0, 3, 0), glm::dvec3(0, near, 0)};
  const auto result = CalculateMeasurementPlanarArea(std::array{Loop{outlined}});
  ASSERT_EQ(result.error, PlanarAreaError::None);
  ASSERT_EQ(result.planarLoops.size(), 1u);
  EXPECT_EQ(result.planarLoops.front().size(), 4u);
  EXPECT_NEAR(result.area, 12.0, 1e-12);
  EXPECT_NEAR(result.perimeter, 14.0, 1e-12);

  const std::array duplicated{glm::dvec3(0, 0, 0), glm::dvec3(4, 0, 0), glm::dvec3(4, near, 0),
                              glm::dvec3(4, 3, 0), glm::dvec3(0, 3, 0)};
  const auto invalid = CalculateMeasurementPlanarArea(std::array{Loop{duplicated}});
  EXPECT_EQ(invalid.error, PlanarAreaError::DegenerateLoop);
  EXPECT_EQ(invalid.offendingLoop, 0u);
  EXPECT_EQ(invalid.offendingVertex, 1u);
}

TEST(MeasurementPlanarArea, RejectsSelfCrossingsAndBacktrackingBeforePublishing) {
  const Ring crossed{{{0, 0, 0}, {4, 3, 0}, {0, 3, 0}, {4, 0, 0}}};
  const auto bowtie = CalculateMeasurementPlanarArea(std::array{Loop{crossed}});
  EXPECT_EQ(bowtie.error, PlanarAreaError::SelfIntersection);
  EXPECT_EQ(bowtie.offendingLoop, 0u);
  EXPECT_DOUBLE_EQ(bowtie.area, 0.0);
  EXPECT_TRUE(bowtie.planarLoops.empty());
  EXPECT_TRUE(bowtie.fillTriangles.empty());

  const std::array doubled{glm::dvec3(0, 0, 0), glm::dvec3(4, 0, 0), glm::dvec3(2, 0, 0),
                            glm::dvec3(4, 3, 0), glm::dvec3(0, 3, 0)};
  const auto overlap = CalculateMeasurementPlanarArea(std::array{Loop{doubled}});
  EXPECT_EQ(overlap.error, PlanarAreaError::SelfIntersection);
  EXPECT_EQ(overlap.offendingVertex, 1u);
}

TEST(MeasurementPlanarArea, RejectsOutsideTouchingCrossingAndNestedHoles) {
  const auto outer = Square(0, 0, 4, 3);
  const auto outside = Square(5, 1, 6, 2);
  const auto touching = Square(0, 1, 1, 2);
  const auto secondHole = Square(2.0, 1.0, 3.0, 2.0);
  const auto firstHole = Square(1.0, 0.5, 2.5, 2.5);
  const auto nested = Square(1.5, 1.0, 1.9, 1.5);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{outer}, Loop{outside}}).error,
            PlanarAreaError::HoleOutside);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{outer}, Loop{touching}}).error,
            PlanarAreaError::IntersectingLoops);
  const auto crossing = CalculateMeasurementPlanarArea(
      std::array{Loop{outer}, Loop{firstHole}, Loop{secondHole}});
  EXPECT_EQ(crossing.error, PlanarAreaError::IntersectingLoops);
  EXPECT_EQ(crossing.offendingLoop, 2u);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{outer}, Loop{firstHole}, Loop{nested}}).error,
            PlanarAreaError::NestedHoles);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{outer}, Loop{nested}, Loop{firstHole}}).error,
            PlanarAreaError::NestedHoles);
}

TEST(MeasurementPlanarArea, RejectsIncompleteCollinearAndNonFiniteInput) {
  const std::array collinear{glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(2, 0, 0)};
  EXPECT_EQ(CalculateMeasurementPlanarArea({}).error, PlanarAreaError::InsufficientPoints);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{collinear}.first(2)}).error,
            PlanarAreaError::InsufficientPoints);
  EXPECT_EQ(CalculateMeasurementPlanarArea(std::array{Loop{collinear}}).error,
            PlanarAreaError::DegenerateLoop);
  auto nonFinite = Square(0, 0, 1, 1);
  nonFinite[2].z = std::numeric_limits<double>::infinity();
  const auto invalid = CalculateMeasurementPlanarArea(std::array{Loop{nonFinite}}, MeasurementAreaPlane::XY);
  EXPECT_EQ(invalid.error, PlanarAreaError::NonFinitePoint);
  EXPECT_EQ(invalid.offendingLoop, 0u);
  EXPECT_EQ(invalid.offendingVertex, 2u);
}

} // namespace
} // namespace container::renderer

#include "Container/renderer/bim/ViewportMeasurementAngle.h"

#include <gtest/gtest.h>
#include <glm/geometric.hpp>
#include <glm/mat4x4.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>

namespace container::renderer {
namespace {

using Edge = std::array<glm::dvec3, 2>;
using Facet = std::array<glm::dvec3, 3>;

constexpr double kPi = std::numbers::pi;
constexpr glm::dvec3 kOrigin(0.0);
constexpr glm::dvec3 kX(1.0, 0.0, 0.0);
constexpr glm::dvec3 kY(0.0, 1.0, 0.0);
constexpr glm::dvec3 kZ(0.0, 0.0, 1.0);

void ExpectArcBasis(const ViewportMeasurementAngle &angle, glm::dvec3 expectedEnd) {
  EXPECT_NEAR(glm::length(angle.startDirection), 1.0, 1e-12);
  EXPECT_NEAR(glm::length(angle.arcTangent), 1.0, 1e-12);
  EXPECT_NEAR(glm::dot(angle.arcTangent, angle.startDirection), 0.0, 1e-12);
  const glm::dvec3 arcEnd = std::cos(angle.radians) * angle.startDirection +
                            std::sin(angle.radians) * angle.arcTangent;
  EXPECT_NEAR(glm::length(arcEnd - glm::normalize(expectedEnd)), 0.0, 1e-12);
}

template <size_t Size>
std::array<glm::dvec3, Size> TransformPoints(const std::array<glm::dvec3, Size> &points,
                                           const glm::dmat4 &worldFromLocal) {
  std::array<glm::dvec3, Size> result{};
  std::ranges::transform(points, result.begin(), [&](glm::dvec3 point) {
    return glm::dvec3(worldFromLocal * glm::dvec4(point, 1.0));
  });
  return result;
}

TEST(ViewportMeasurementAngle, PointAnglesUseInteriorAtBAndProduceStableArcBases) {
  const glm::dvec3 b(10000.0, 7.0, -350.0);
  const glm::dvec3 a = b + 2.0 * kX;
  struct Case {
    glm::dvec3 toC;
    double expectedRadians;
  };
  const std::array cases{Case{kX, 0.0}, Case{kX + kY, kPi / 4.0},
                         Case{kY, kPi / 2.0}, Case{-kX, kPi}};
  for (const auto &test : cases) {
    const glm::dvec3 c = b + test.toC;
    const auto forward = MeasureViewportPointAngle(a, b, c);
    const auto reversed = MeasureViewportPointAngle(c, b, a);
    ASSERT_TRUE(forward && reversed);
    EXPECT_DOUBLE_EQ(forward->radians, test.expectedRadians);
    EXPECT_DOUBLE_EQ(reversed->radians, test.expectedRadians);
    EXPECT_EQ(forward->startDirection, kX);
    ExpectArcBasis(*forward, test.toC);
    ExpectArcBasis(*reversed, kX);
  }
}

TEST(ViewportMeasurementAngle, PointAnglesRetainSmallDeviationsFromParallel) {
  constexpr double delta = 1e-9;
  const auto nearlyParallel = MeasureViewportPointAngle(kX, kOrigin, {1.0, delta, 0.0});
  const auto nearlyAntiparallel = MeasureViewportPointAngle(kX, kOrigin, {-1.0, delta, 0.0});
  ASSERT_TRUE(nearlyParallel && nearlyAntiparallel);
  EXPECT_NEAR(nearlyParallel->radians, delta, 1e-18);
  EXPECT_NEAR(nearlyAntiparallel->radians, kPi - delta, 1e-15);
  ExpectArcBasis(*nearlyParallel, {1.0, delta, 0.0});
  ExpectArcBasis(*nearlyAntiparallel, {-1.0, delta, 0.0});
}

TEST(ViewportMeasurementAngle, MeasuresSmallerUnorientedAngleBetweenDisjointEdges) {
  const Edge first{glm::dvec3(1.0, 4.0, 1.0), glm::dvec3(2.0, 4.0, 1.0)};
  const Edge second{glm::dvec3(-4.0, 3.0, 2.0), glm::dvec3(-5.0, 2.0, 2.0)};
  const auto angle = MeasureViewportEdgeAngle(first, second);
  const auto reversed = MeasureViewportEdgeAngle({second[1], second[0]}, {first[1], first[0]});
  ASSERT_TRUE(angle && reversed);
  EXPECT_DOUBLE_EQ(angle->radians, kPi / 4.0);
  EXPECT_DOUBLE_EQ(reversed->radians, angle->radians);
  ExpectArcBasis(*angle, kX + kY);
  ExpectArcBasis(*reversed, kX);
  const auto parallel = MeasureViewportEdgeAngle(first, {first[1], first[0]});
  ASSERT_TRUE(parallel);
  EXPECT_DOUBLE_EQ(parallel->radians, 0.0);
  ExpectArcBasis(*parallel, kX);
}

TEST(ViewportMeasurementAngle, FacetAngleIgnoresWindingAndPlaneOffset) {
  const Facet xy{kOrigin, kX, kY};
  const Facet tilted{kOrigin, kX, kY + kZ};
  const Facet perpendicular{kOrigin, kZ, kX};
  const Facet parallelOpposite{kZ, kY + kZ, kX + kZ};
  const auto fortyFive = MeasureViewportFaceAngle(xy, tilted);
  const auto ninety = MeasureViewportFaceAngle(xy, perpendicular);
  const auto zero = MeasureViewportFaceAngle(xy, parallelOpposite);
  const auto reversed = MeasureViewportFaceAngle({tilted[0], tilted[2], tilted[1]}, xy);
  ASSERT_TRUE(fortyFive && ninety && zero && reversed);
  EXPECT_DOUBLE_EQ(fortyFive->radians, kPi / 4.0);
  EXPECT_DOUBLE_EQ(ninety->radians, kPi / 2.0);
  EXPECT_DOUBLE_EQ(zero->radians, 0.0);
  EXPECT_DOUBLE_EQ(reversed->radians, fortyFive->radians);
  ExpectArcBasis(*fortyFive, kZ - kY);
  ExpectArcBasis(*ninety, kY);
  ExpectArcBasis(*zero, kZ);
  ExpectArcBasis(*reversed, -kZ);
}

TEST(ViewportMeasurementAngle, ComputesAnglesFromRotatedNonuniformlyScaledWorldGeometry) {
  // Rotate +90 degrees about Y after a (2, 3, 0.5) scale and then translate.
  const glm::dmat4 worldFromLocal{{0.0, 0.0, -2.0, 0.0},
                                  {0.0, 3.0, 0.0, 0.0},
                                  {0.5, 0.0, 0.0, 0.0},
                                  {2000000.0, 500.0, 10000000.0, 1.0}};
  const auto worldA = TransformPoints(Edge{kOrigin, kX}, worldFromLocal);
  const auto worldB = TransformPoints(Edge{kOrigin, kX + kY}, worldFromLocal);
  const auto planeA = TransformPoints(Facet{kOrigin, kX, kY}, worldFromLocal);
  const auto planeB = TransformPoints(Facet{kOrigin, kX, kY + kZ}, worldFromLocal);
  const auto point = MeasureViewportPointAngle(worldA[1], worldA[0], worldB[1]);
  const auto edge = MeasureViewportEdgeAngle(worldA, worldB);
  const auto face = MeasureViewportFaceAngle(planeA, planeB);
  ASSERT_TRUE(point && edge && face);
  EXPECT_NEAR(point->radians, std::atan2(3.0, 2.0), 1e-12);
  EXPECT_DOUBLE_EQ(point->radians, edge->radians);
  EXPECT_NEAR(face->radians, std::atan2(0.5, 3.0), 1e-12);
  ExpectArcBasis(*face, {6.0, -1.0, 0.0});
}

TEST(ViewportMeasurementAngle, SupportsSmallAndLargeValidDirectionsWithoutSquaringTheirLengths) {
  for (const double magnitude : {1e-250, 1e250}) {
    const auto point = MeasureViewportPointAngle(magnitude * kX, kOrigin,
                                                  magnitude * (kX + kY));
    const auto face = MeasureViewportFaceAngle({kOrigin, magnitude * kX, magnitude * kY},
                                                {kOrigin, magnitude * kZ, magnitude * kX});
    ASSERT_TRUE(point && face);
    EXPECT_DOUBLE_EQ(point->radians, kPi / 4.0);
    EXPECT_DOUBLE_EQ(face->radians, kPi / 2.0);
  }
}

TEST(ViewportMeasurementAngle, RejectsCoincidentArmsDegenerateFacetsAndNonfiniteGeometry) {
  const glm::dvec3 invalid(std::numeric_limits<double>::infinity(), 0.0, 0.0);
  EXPECT_FALSE(MeasureViewportPointAngle(kOrigin, kOrigin, kX));
  EXPECT_FALSE(MeasureViewportPointAngle(kX, kOrigin, kOrigin));
  EXPECT_FALSE(MeasureViewportPointAngle(kX, invalid, kY));
  EXPECT_FALSE(MeasureViewportEdgeAngle({kOrigin, kOrigin}, {kOrigin, kY}));
  EXPECT_FALSE(MeasureViewportEdgeAngle({kOrigin, kX}, {kY, invalid}));
  EXPECT_FALSE(MeasureViewportFaceAngle({kOrigin, kX, kY}, {kOrigin, kX, kOrigin}));
  EXPECT_FALSE(MeasureViewportFaceAngle({kOrigin, kX, kY}, {kOrigin, kX, 2.0 * kX}));
  EXPECT_FALSE(MeasureViewportFaceAngle({kOrigin, kX, kY}, {kOrigin, kX, invalid}));
}

} // namespace
} // namespace container::renderer

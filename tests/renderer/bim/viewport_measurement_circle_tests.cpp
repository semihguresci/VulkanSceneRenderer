#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementCircle.h"

#include <glm/geometric.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

using namespace container::renderer;

namespace {

constexpr double kTurn = 2.0 * std::numbers::pi;
const glm::dvec3 kU = glm::normalize(glm::dvec3(2.0, -1.0, 0.0));
const glm::dvec3 kNormal = glm::normalize(glm::dvec3(1.0, 2.0, 3.0));
const glm::dvec3 kV = glm::cross(kNormal, kU);

glm::dvec3 CirclePoint(double angle, double radius = 0.010) {
  return radius * (std::cos(angle) * kU + std::sin(angle) * kV);
}

std::vector<glm::dvec3> Rim(size_t count, glm::dvec3 center = glm::dvec3(0.0)) {
  std::vector<glm::dvec3> points;
  for (size_t i = 0; i < count; ++i)
    points.push_back(center + CirclePoint(kTurn * static_cast<double>(i) / static_cast<double>(count)));
  return points;
}

} // namespace

TEST(ViewportMeasurementCircle, TiltedTwentyMillimetreLoopRemainsStableAcrossRepeatedPlacements) {
  const glm::dvec3 origin(12.5, -4.25, 7.75);
  auto points = Rim(48, origin);
  const auto first = FitViewportMeasurementCircle(points, MeasurementCircleInput::ClosedBoundary);
  ASSERT_TRUE(first.valid());
  EXPECT_EQ(first.sampleCount, 48u);
  EXPECT_NEAR(first.radius * 2000.0, 20.0, 1e-10);
  EXPECT_NEAR(glm::length(first.center - origin), 0.0, 1e-12);
  EXPECT_NEAR(glm::length(first.axis - kNormal), 0.0, 1e-12);
  EXPECT_NEAR(first.coverageDegrees, 352.5, 1e-9);
  EXPECT_NEAR(first.radialRms, 0.0, 1e-12);
  EXPECT_NEAR(first.planarityMaximum, 0.0, 1e-12);

  const glm::dvec3 distantCenter(2e8, -3e8, 7e8);
  points = Rim(48, distantCenter);
  std::ranges::reverse(points);
  points.push_back(points.front());
  const auto repeated = FitViewportMeasurementCircle(points, MeasurementCircleInput::ClosedBoundary);
  ASSERT_TRUE(repeated.valid());
  EXPECT_EQ(repeated.sampleCount, 48u);
  EXPECT_NEAR(repeated.radius, first.radius, 2e-7);
  EXPECT_NEAR(glm::length(repeated.center - distantCenter), 0.0, 2e-7);
  EXPECT_NEAR(glm::length(repeated.axis - first.axis), 0.0, 1e-5);
}

TEST(ViewportMeasurementCircle, ThreePickedPointsSupportAnExactVerticalQuarterArc) {
  const std::array points{glm::dvec3(4.01, 2.0, 3.0),
      glm::dvec3(4.0 + std::sqrt(0.5) * 0.01, 2.0 + std::sqrt(0.5) * 0.01, 3.0),
      glm::dvec3(4.0, 2.01, 3.0)};
  const auto fit = FitViewportMeasurementCircle(points);
  ASSERT_TRUE(fit.valid());
  EXPECT_EQ(fit.sampleCount, 3u);
  EXPECT_NEAR(fit.radius, 0.01, 1e-12);
  EXPECT_NEAR(glm::length(fit.center - glm::dvec3(4.0, 2.0, 3.0)), 0.0, 1e-12);
  EXPECT_NEAR(glm::length(fit.axis - glm::dvec3(0.0, 0.0, 1.0)), 0.0, 1e-12);
  EXPECT_NEAR(fit.coverageDegrees, 90.0, 1e-10);
  EXPECT_EQ(FitViewportMeasurementCircle(points, MeasurementCircleInput::ClosedBoundary).status,
            MeasurementCircleStatus::InsufficientPoints);
}

TEST(ViewportMeasurementCircle, NoisyRimReportsResidualsAndPhysicalTolerance) {
  std::vector<glm::dvec3> points;
  for (int i = 0; i < 64; ++i) {
    const double angle = kTurn * i / 64.0;
    points.push_back(CirclePoint(angle, 0.010 + 0.00002 * std::sin(5.0 * angle)) +
                     kNormal * (0.00001 * std::sin(7.0 * angle)));
  }
  const auto fit = FitViewportMeasurementCircle(points, MeasurementCircleInput::ClosedBoundary);
  ASSERT_TRUE(fit.valid());
  EXPECT_NEAR(fit.radius, 0.01, 1e-10);
  EXPECT_NEAR(fit.radialRms, 0.00002 / std::sqrt(2.0), 1e-10);
  EXPECT_NEAR(fit.radialMaximum, 0.00002, 1e-10);
  EXPECT_NEAR(fit.planarityMaximum, 0.00001, 1e-10);
  EXPECT_NEAR(fit.radialTolerance, 0.0001, 1e-10);
  EXPECT_NEAR(fit.planarityTolerance, 0.00005, 1e-10);
  EXPECT_NEAR(fit.relativeRadialRms(), 0.002 / std::sqrt(2.0), 1e-8);
}

TEST(ViewportMeasurementCircle, EllipticalAndNonplanarRimsRemainUnqualified) {
  std::vector<glm::dvec3> ellipse, warped;
  for (int i = 0; i < 32; ++i) {
    const double angle = kTurn * i / 32.0;
    ellipse.push_back(0.012 * std::cos(angle) * kU + 0.009 * std::sin(angle) * kV);
    warped.push_back(CirclePoint(angle) + 0.001 * std::sin(2.0 * angle) * kNormal);
  }
  const auto ellipticFit = FitViewportMeasurementCircle(ellipse, MeasurementCircleInput::ClosedBoundary);
  EXPECT_EQ(ellipticFit.status, MeasurementCircleStatus::NonCircular);
  EXPECT_GT(ellipticFit.radialMaximum, ellipticFit.radialTolerance);
  EXPECT_LT(ellipticFit.planarityMaximum, ellipticFit.planarityTolerance);
  const auto warpedFit = FitViewportMeasurementCircle(warped, MeasurementCircleInput::ClosedBoundary);
  EXPECT_EQ(warpedFit.status, MeasurementCircleStatus::NonPlanar);
  EXPECT_GT(warpedFit.planarityMaximum, warpedFit.planarityTolerance);
}

TEST(ViewportMeasurementCircle, DistinguishesInsufficientArcFromDegenerateAndInvalidPoints) {
  const std::array scarce{CirclePoint(0.0), CirclePoint(0.3), CirclePoint(0.6)};
  EXPECT_EQ(FitViewportMeasurementCircle(scarce).status, MeasurementCircleStatus::InsufficientArc);
  const std::array tinyArc{CirclePoint(0.0), CirclePoint(0.000001), CirclePoint(0.000002)};
  EXPECT_EQ(FitViewportMeasurementCircle(tinyArc).status, MeasurementCircleStatus::Degenerate);
  const std::array collinear{glm::dvec3(0.0), glm::dvec3(1.0), glm::dvec3(2.0)};
  EXPECT_EQ(FitViewportMeasurementCircle(collinear).status, MeasurementCircleStatus::Degenerate);
  const std::array duplicates{scarce[0], scarce[1], scarce[1]};
  EXPECT_EQ(FitViewportMeasurementCircle(duplicates).status, MeasurementCircleStatus::InsufficientPoints);
  const std::array invalid{scarce[0], scarce[1], glm::dvec3(std::numeric_limits<double>::quiet_NaN())};
  EXPECT_EQ(FitViewportMeasurementCircle(invalid).status, MeasurementCircleStatus::NonFinitePoint);
}

TEST(ViewportMeasurementCircle, ClosedBoundaryRejectsSamplesInStarOrderOrOnPartialArc) {
  const auto ring = Rim(7);
  std::vector<glm::dvec3> star, partial;
  for (size_t i = 0; i < ring.size(); ++i) {
    star.push_back(ring[(2 * i) % ring.size()]);
    partial.push_back(CirclePoint(kTurn * static_cast<double>(i) / 11.0));
  }
  EXPECT_EQ(FitViewportMeasurementCircle(star, MeasurementCircleInput::ClosedBoundary).status,
            MeasurementCircleStatus::NonCircular);
  EXPECT_TRUE(FitViewportMeasurementCircle(star).valid());
  EXPECT_EQ(FitViewportMeasurementCircle(partial, MeasurementCircleInput::ClosedBoundary).status,
            MeasurementCircleStatus::InsufficientArc);
}

TEST(ViewportMeasurementCircle, SelectedAnnulusReturnsTwoOrderedLoopsWithAuthoredCornerWitnesses) {
  const auto rim = Rim(8);
  std::vector<MeasurementSurfaceTriangle> triangles;
  std::vector<uint32_t> ids;
  for (uint32_t i = 0; i < 8; ++i) {
    const uint32_t next = (i + 1) % 8;
    const uint32_t face = 100 + 2 * i;
    triangles.push_back({face, {i, i + 8, next + 8}, {rim[i], 2.0 * rim[i], 2.0 * rim[next]}});
    triangles.push_back({face + 1, {i, next + 8, next}, {rim[i], 2.0 * rim[next], rim[next]}});
    ids.push_back(face);
    ids.push_back(face + 1);
  }
  // Boundary traversal must still record the outgoing edge in walk order when
  // an authored face winds the other way from its neighbours.
  std::swap(triangles[4].vertexIds[1], triangles[4].vertexIds[2]);
  std::swap(triangles[4].worldPositions[1], triangles[4].worldPositions[2]);
  const MeasurementSurfaceTopology topology(std::move(triangles));
  const auto result = topology.boundaryLoops(ids, 2, 8);
  ASSERT_EQ(result.loops.size(), 2u);
  EXPECT_FALSE(result.truncated);
  std::vector<double> radii;
  bool reversedEdge = false;
  for (const auto &loop : result.loops) {
    ASSERT_EQ(loop.size(), 8u);
    std::vector<glm::dvec3> samples;
    for (const auto &corner : loop) {
      const auto *face = topology.triangle(corner.face);
      ASSERT_TRUE(face);
      ASSERT_LT(corner.corner, 3u);
      ASSERT_LT(corner.nextCorner, 3u);
      EXPECT_NE(corner.corner, corner.nextCorner);
      reversedEdge |= corner.nextCorner != (corner.corner + 1) % 3;
      samples.push_back(face->worldPositions[corner.corner]);
    }
    for (size_t i = 0; i < loop.size(); ++i) {
      const auto &positions = topology.triangle(loop[i].face)->worldPositions;
      EXPECT_EQ(positions[loop[i].nextCorner], samples[(i + 1) % samples.size()]);
    }
    const auto fit = FitViewportMeasurementCircle(samples, MeasurementCircleInput::ClosedBoundary);
    ASSERT_TRUE(fit.valid());
    radii.push_back(fit.radius);
  }
  EXPECT_TRUE(reversedEdge);
  std::ranges::sort(radii);
  EXPECT_NEAR(radii[0], 0.01, 1e-12);
  EXPECT_NEAR(radii[1], 0.02, 1e-12);
  const auto cappedLoops = topology.boundaryLoops(ids, 1, 8);
  EXPECT_EQ(cappedLoops.loops.size(), 1u);
  EXPECT_TRUE(cappedLoops.truncated);
  const auto cappedCorners = topology.boundaryLoops(ids, 2, 7);
  EXPECT_TRUE(cappedCorners.loops.empty());
  EXPECT_TRUE(cappedCorners.truncated);
}

TEST(ViewportMeasurementCircle, NonManifoldSelectedEdgeCannotSupplyRimWitnesses) {
  const glm::dvec3 a(0, 0, 0), b(1, 0, 0), c(0, 1, 0), d(0, -1, 0), e(0, 0, 1);
  const MeasurementSurfaceTopology topology({
      {10, {0, 1, 2}, {a, b, c}}, {20, {1, 0, 3}, {b, a, d}}, {30, {0, 1, 4}, {a, b, e}},
  });
  const std::array oneFace{10u};
  const auto rim = topology.boundaryLoops(oneFace, 2, 12);
  EXPECT_TRUE(rim.loops.empty());
  EXPECT_FALSE(rim.truncated);
}

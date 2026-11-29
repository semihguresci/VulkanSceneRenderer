#include "Container/renderer/bim/BimMeasurementSnapping.h"

#include <gtest/gtest.h>

#include <array>
#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <vector>

using container::renderer::BestBimSnapCandidate;
using container::renderer::BimBoundsSnapInput;
using container::renderer::BimMeasurementResult;
using container::renderer::BimSnapCandidate;
using container::renderer::BimSnapKind;
using container::renderer::BuildBimBoundsSnapCandidates;
using container::renderer::ComputeBimAngleDegrees;
using container::renderer::ComputeBimMeasurement;
using container::renderer::ComputeBimPolygonArea;
using container::renderer::IntersectMeasurementTriangle;
using container::renderer::MakeMeasurementPickRay;
using container::renderer::MeasurementPickRay;
using container::renderer::MeasurementRayMayReachSphere;
using container::renderer::MeasurementSnapKind;
using container::renderer::MeasurementSurfaceHit;
using container::renderer::MeasurementTriangleCullMode;
using container::renderer::ProjectMeasurementPoint;
using container::renderer::ResolveMeasurementBoundsSnap;
using container::renderer::ResolveMeasurementSnap;

namespace {

constexpr glm::dvec2 kViewport{400.0, 400.0};
const std::array<glm::dvec3, 3> kObliqueTriangle{
    glm::dvec3{-1.0, -1.0, -4.0}, glm::dvec3{1.0, -1.0, -6.0},
    glm::dvec3{-1.0, 1.0, -5.0}};

glm::dmat4 MeasurementOrthoProjection() {
  return glm::dmat4(container::math::orthoRH_ReverseZ(-2.0f, 2.0f, -2.0f, 2.0f,
                                                      0.1f, 100.0f));
}

} // namespace

TEST(BimMeasurementSnappingTests, PrefersClosestVertexWithinPixelRadius) {
  const std::array candidates{
      BimSnapCandidate{.kind = BimSnapKind::Vertex,
                       .objectIndex = 1u,
                       .worldPosition = {1.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 8.0f,
                       .label = "far vertex"},
      BimSnapCandidate{.kind = BimSnapKind::Vertex,
                       .objectIndex = 2u,
                       .worldPosition = {2.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 2.0f,
                       .label = "near vertex"},
      BimSnapCandidate{.kind = BimSnapKind::Vertex,
                       .objectIndex = 3u,
                       .worldPosition = {3.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 12.0f,
                       .label = "outside vertex"}};
  const std::array allowed{BimSnapKind::Vertex};

  const std::optional<BimSnapCandidate> best =
      BestBimSnapCandidate(candidates, 10.0f, allowed);

  ASSERT_TRUE(best.has_value());
  EXPECT_EQ(best->objectIndex, 2u);
  EXPECT_EQ(best->label, "near vertex");

  const std::optional<BimSnapCandidate> outside =
      BestBimSnapCandidate(candidates, 1.0f, allowed);
  EXPECT_FALSE(outside.has_value());
}

TEST(BimMeasurementSnappingTests, FallsBackToEdgeMidpointThenBoundsCenter) {
  const std::array candidates{
      BimSnapCandidate{.kind = BimSnapKind::Vertex,
                       .objectIndex = 1u,
                       .worldPosition = {1.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 1.0f,
                       .label = "disallowed vertex"},
      BimSnapCandidate{.kind = BimSnapKind::BoundsCenter,
                       .objectIndex = 2u,
                       .worldPosition = {2.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 2.0f,
                       .label = "closer bounds center"},
      BimSnapCandidate{.kind = BimSnapKind::EdgeMidpoint,
                       .objectIndex = 3u,
                       .worldPosition = {3.0f, 0.0f, 0.0f},
                       .screenDistancePixels = 7.0f,
                       .label = "priority edge midpoint"}};
  const std::array allowed{BimSnapKind::EdgeMidpoint,
                           BimSnapKind::BoundsCenter};

  const std::optional<BimSnapCandidate> best =
      BestBimSnapCandidate(candidates, 10.0f, allowed);

  ASSERT_TRUE(best.has_value());
  EXPECT_EQ(best->kind, BimSnapKind::EdgeMidpoint);
  EXPECT_EQ(best->label, "priority edge midpoint");

  const std::array onlyBounds{BimSnapKind::BoundsCenter};
  const std::optional<BimSnapCandidate> fallback =
      BestBimSnapCandidate(candidates, 10.0f, onlyBounds);

  ASSERT_TRUE(fallback.has_value());
  EXPECT_EQ(fallback->kind, BimSnapKind::BoundsCenter);
}

TEST(BimMeasurementSnappingTests, ReportsDistanceAngleAreaAndElevationDelta) {
  const BimMeasurementResult measurement =
      ComputeBimMeasurement({0.0f, 1.0f, 0.0f}, {3.0f, 5.0f, 4.0f});

  EXPECT_NEAR(measurement.distance, std::sqrt(41.0f), 1.0e-5f);
  EXPECT_NEAR(measurement.horizontalDistance, 5.0f, 1.0e-5f);
  EXPECT_NEAR(measurement.elevationDelta, 4.0f, 1.0e-5f);
  EXPECT_NEAR(measurement.angleDegrees, 38.659809f, 1.0e-4f);

  EXPECT_NEAR(ComputeBimAngleDegrees({1.0f, 0.0f, 0.0f},
                                     {0.0f, 0.0f, 0.0f},
                                     {0.0f, 0.0f, 1.0f}),
              90.0f, 1.0e-5f);

  const std::vector<glm::vec3> polygon{{0.0f, 0.0f, 0.0f},
                                       {4.0f, 0.0f, 0.0f},
                                       {4.0f, 0.0f, 3.0f},
                                       {0.0f, 0.0f, 3.0f}};
  EXPECT_NEAR(ComputeBimPolygonArea(polygon, {0.0f, 1.0f, 0.0f}), 12.0f,
              1.0e-5f);
}

TEST(BimMeasurementSnappingTests,
     BuildsBoundsCandidatesWhenMissingFloorElevationIsDisabled) {
  BimBoundsSnapInput bounds{};
  bounds.objectIndex = 42u;
  bounds.min = {-1.0f, 0.0f, -2.0f};
  bounds.max = {3.0f, 4.0f, 2.0f};
  bounds.floorElevation = std::numeric_limits<float>::quiet_NaN();
  bounds.includeFloorElevation = false;

  const std::vector<BimSnapCandidate> candidates =
      BuildBimBoundsSnapCandidates(bounds);

  EXPECT_EQ(candidates.size(), 27u);
  EXPECT_TRUE(std::ranges::any_of(candidates, [](const BimSnapCandidate &snap) {
    return snap.kind == BimSnapKind::BoundsCenter;
  }));
  EXPECT_FALSE(std::ranges::any_of(candidates, [](const BimSnapCandidate &snap) {
    return snap.kind == BimSnapKind::FloorElevation;
  }));
}

TEST(BimMeasurementSnappingTests,
     ComputesTrueThreeDimensionalTriangleAreaWithoutProjectionNormal) {
  const std::array<glm::vec3, 3> verticalTriangle{
      glm::vec3{0.0f, 0.0f, 0.0f}, glm::vec3{0.0f, 3.0f, 0.0f},
      glm::vec3{0.0f, 0.0f, 4.0f}};

  EXPECT_NEAR(ComputeBimPolygonArea(verticalTriangle, {0.0f, 0.0f, 0.0f}),
              6.0f, 1.0e-5f);
  EXPECT_NEAR(ComputeBimPolygonArea(verticalTriangle, {0.0f, 1.0f, 0.0f}),
              0.0f, 1.0e-5f);
}

TEST(BimMeasurementSnappingTests, ObliqueTriangleUsesSurfaceAndExplicitBounds) {
  const glm::dmat4 projection = MeasurementOrthoProjection();
  const glm::dvec2 cursor{175.0, 225.0};
  const auto ray = MakeMeasurementPickRay(glm::inverse(projection), kViewport, cursor);
  ASSERT_TRUE(ray);
  const auto hit = IntersectMeasurementTriangle(ray->origin, ray->direction,
                                                kObliqueTriangle, glm::dmat4(1.0));
  ASSERT_TRUE(hit);
  EXPECT_EQ(hit->worldPosition, glm::dvec3(-0.25, -0.25, -5.125));
  const auto face = ResolveMeasurementSnap(*hit, MeasurementSnapKind::FaceInterior,
                                           projection, kViewport, cursor, 8.0);
  ASSERT_TRUE(face);
  EXPECT_EQ(face->kind, MeasurementSnapKind::FaceInterior);
  EXPECT_EQ(face->worldPosition, hit->worldPosition);

  const glm::dvec2 emptyCorner{300.0, 100.0};
  const auto cornerRay = MakeMeasurementPickRay(glm::inverse(projection), kViewport,
                                                emptyCorner);
  ASSERT_TRUE(cornerRay);
  EXPECT_FALSE(IntersectMeasurementTriangle(cornerRay->origin, cornerRay->direction,
                                            kObliqueTriangle, glm::dmat4(1.0)));
  const auto bounds = ResolveMeasurementBoundsSnap(
      MeasurementSnapKind::BoundsCorner, {-1.0, -1.0, -6.0}, {1.0, 1.0, -4.0},
      projection, kViewport, emptyCorner, 8.0);
  ASSERT_TRUE(bounds);
  EXPECT_EQ(bounds->kind, MeasurementSnapKind::BoundsCorner);
  EXPECT_NEAR(bounds->worldPosition.x, 1.0, 1.0e-12);
  EXPECT_NEAR(bounds->worldPosition.y, 1.0, 1.0e-12);
}

TEST(BimMeasurementSnappingTests, OverlappingOccurrencesKeepTheirActualDepth) {
  const glm::dmat4 projection = MeasurementOrthoProjection();
  const glm::dvec2 cursor{175.0, 225.0};
  const auto ray = MakeMeasurementPickRay(glm::inverse(projection), kViewport, cursor);
  ASSERT_TRUE(ray);
  const glm::dmat4 behind = glm::translate(glm::dmat4(1.0), glm::dvec3(0.0, 0.0, -4.0));
  const auto front = IntersectMeasurementTriangle(ray->origin, ray->direction,
                                                  kObliqueTriangle, glm::dmat4(1.0));
  const auto back = IntersectMeasurementTriangle(ray->origin, ray->direction,
                                                 kObliqueTriangle, behind);
  ASSERT_TRUE(front && back);
  EXPECT_NEAR(back->distance - front->distance, 4.0, 1.0e-12);
  const auto frontProjection = ProjectMeasurementPoint(projection, kViewport,
                                                        front->worldPosition);
  const auto backProjection = ProjectMeasurementPoint(projection, kViewport,
                                                       back->worldPosition);
  ASSERT_TRUE(frontProjection && backProjection);
  EXPECT_EQ(frontProjection->screenPixels, backProjection->screenPixels);
  EXPECT_GT(frontProjection->depth, backProjection->depth);

  const auto occluded = ResolveMeasurementSnap(
      *back, MeasurementSnapKind::HitPoint, projection, kViewport, cursor, 8.0,
      [&](glm::dvec3 point) {
        const auto projected = ProjectMeasurementPoint(projection, kViewport, point);
        return projected && projected->depth >= frontProjection->depth;
      });
  EXPECT_FALSE(occluded);
}

TEST(BimMeasurementSnappingTests, FaceInteriorExcludesExactEdgesWhileHitPointDoesNot) {
  const glm::dmat4 projection = MeasurementOrthoProjection();
  const glm::dvec2 cursor{200.0, 300.0};
  const auto ray = MakeMeasurementPickRay(glm::inverse(projection), kViewport, cursor);
  ASSERT_TRUE(ray);
  const auto hit = IntersectMeasurementTriangle(ray->origin, ray->direction,
                                                kObliqueTriangle, glm::dmat4(1.0));
  ASSERT_TRUE(hit);
  EXPECT_EQ(hit->worldPosition, glm::dvec3(0.0, -1.0, -5.0));
  EXPECT_TRUE(ResolveMeasurementSnap(*hit, MeasurementSnapKind::HitPoint,
                                      projection, kViewport, cursor, 8.0));
  EXPECT_FALSE(ResolveMeasurementSnap(*hit, MeasurementSnapKind::FaceInterior,
                                       projection, kViewport, cursor, 8.0));
}

TEST(BimMeasurementSnappingTests, NonuniformInstanceTransformRetainsSourceAndPrecision) {
  const glm::dvec3 origin(1.0e9, -1.0e9, 3.0e8);
  const glm::dmat4 transform = glm::scale(glm::translate(glm::dmat4(1.0), origin),
                                         glm::dvec3(2.0, 3.0, 0.5));
  const std::array<glm::dvec3, 3> authored{
      glm::dvec3{0.0, 0.0, -0.5}, glm::dvec3{1.0, 0.0, -1.5},
      glm::dvec3{0.0, 1.0, -0.5}};
  auto source = authored;
  const auto hit = IntersectMeasurementTriangle(origin + glm::dvec3(0.5, 0.75, 10.0),
                                                {0.0, 0.0, -2.0}, source, transform,
                                                MeasurementTriangleCullMode::Back);
  ASSERT_TRUE(hit);
  EXPECT_EQ(hit->worldPosition - origin, glm::dvec3(0.5, 0.75, -0.375));
  EXPECT_NEAR(hit->distance, 10.375, 1.0e-12);
  EXPECT_EQ(hit->triangle[1] - origin, glm::dvec3(2.0, 0.0, -0.75));
  EXPECT_EQ(source, authored);
  EXPECT_FALSE(IntersectMeasurementTriangle(origin + glm::dvec3(0.5, 0.75, 10.0),
                                             {0.0, 0.0, -2.0}, source, transform,
                                             MeasurementTriangleCullMode::Front));
}

TEST(BimMeasurementSnappingTests, BroadPhaseHonorsFloatBoundsPrecisionAndNearestHit) {
  const MeasurementPickRay ray{{1.0e9 + 31.0, 0.0, 30.0}, {0.0, 0.0, -1.0}};
  const glm::vec4 cachedSphere(1.0e9f, 0.0f, 0.0f, 0.1f);
  const double noHit = std::numeric_limits<double>::infinity();
  EXPECT_TRUE(MeasurementRayMayReachSphere(ray, cachedSphere, noHit));

  const MeasurementPickRay ordinaryRay{{0.0, 0.0, 0.0}, {0.0, 0.0, -1.0}};
  EXPECT_TRUE(MeasurementRayMayReachSphere(ordinaryRay, {0.0f, 0.0f, -20.0f, 1.0f}, noHit));
  EXPECT_FALSE(MeasurementRayMayReachSphere(ordinaryRay, {0.0f, 0.0f, -20.0f, 1.0f}, 15.0));
  EXPECT_FALSE(MeasurementRayMayReachSphere(ordinaryRay, {3.0f, 0.0f, -20.0f, 1.0f}, noHit));
  EXPECT_TRUE(MeasurementRayMayReachSphere(ordinaryRay, {}, noHit));
}

TEST(BimMeasurementSnappingTests, VertexRadiusUsesPresentationPixelsAtBothScales) {
  const glm::dmat4 projection = MeasurementOrthoProjection();
  const MeasurementSurfaceHit hit{.triangle = kObliqueTriangle};
  const glm::dvec2 baseCursor{107.0, 296.0};
  for (const double scale : {1.0, 2.0}) {
    const auto vertex = ResolveMeasurementSnap(hit, MeasurementSnapKind::Vertex,
                                               projection, kViewport * scale,
                                               baseCursor * scale, 9.0 * scale);
    ASSERT_TRUE(vertex);
    EXPECT_EQ(vertex->worldPosition, kObliqueTriangle[0]);
    EXPECT_NEAR(vertex->screenDistancePixels, std::hypot(7.0, 4.0) * scale, 1.0e-12);
    EXPECT_FALSE(ResolveMeasurementSnap(hit, MeasurementSnapKind::Vertex,
                                         projection, kViewport * scale,
                                         baseCursor * scale, 8.0 * scale));
  }
  EXPECT_FALSE(ResolveMeasurementSnap(hit, MeasurementSnapKind::Vertex, projection,
                                       kViewport * 2.0, baseCursor * 2.0, 9.0));
}

TEST(BimMeasurementSnappingTests, PerspectiveEdgeUsesActualClosestPointAndWorldMidpoint) {
  const glm::dmat4 projection(container::math::perspectiveRH_ReverseZ(
      glm::radians(90.0f), 1.0f, 0.1f, 100.0f));
  const MeasurementSurfaceHit hit{
      .triangle = {glm::dvec3(-1.0, 0.0, -2.0), glm::dvec3(2.0, 0.0, -8.0),
                   glm::dvec3(-2.0, -3.0, -3.0)}};
  const auto start = ProjectMeasurementPoint(projection, kViewport, hit.triangle[0]);
  const auto end = ProjectMeasurementPoint(projection, kViewport, hit.triangle[1]);
  ASSERT_TRUE(start && end);
  const glm::dvec2 cursor = (start->screenPixels + end->screenPixels) * 0.5;
  const auto edge = ResolveMeasurementSnap(hit, MeasurementSnapKind::Edge, projection,
                                            kViewport, cursor, 2.0);
  ASSERT_TRUE(edge);
  EXPECT_EQ(edge->kind, MeasurementSnapKind::Edge);
  EXPECT_NEAR(edge->worldPosition.x, -0.4, 1.0e-12);
  EXPECT_NEAR(edge->worldPosition.z, -3.2, 1.0e-12);
  EXPECT_FALSE(ResolveMeasurementSnap(hit, MeasurementSnapKind::EdgeMidpoint,
                                       projection, kViewport, cursor, 2.0));

  const glm::dvec3 midpoint(0.5, 0.0, -5.0);
  const auto screenMidpoint = ProjectMeasurementPoint(projection, kViewport, midpoint);
  ASSERT_TRUE(screenMidpoint);
  const auto snapMidpoint = ResolveMeasurementSnap(
      hit, MeasurementSnapKind::EdgeMidpoint, projection, kViewport,
      screenMidpoint->screenPixels, 2.0);
  ASSERT_TRUE(snapMidpoint);
  EXPECT_EQ(snapMidpoint->worldPosition, midpoint);
}

TEST(BimMeasurementSnappingTests, EdgeRemainsUsableWhenOneEndpointIsBehindCamera) {
  const glm::dmat4 projection(container::math::perspectiveRH_ReverseZ(
      glm::radians(90.0f), 1.0f, 0.1f, 100.0f));
  const MeasurementSurfaceHit hit{
      .triangle = {glm::dvec3(-0.2, 0.0, 0.05), glm::dvec3(0.8, 0.0, -1.95),
                   glm::dvec3(0.15, -0.8, -1.0)}};
  const glm::dvec3 edgePoint = glm::mix(hit.triangle[0], hit.triangle[1], 0.4);
  const auto projected = ProjectMeasurementPoint(projection, kViewport, edgePoint);
  ASSERT_TRUE(projected);
  const auto candidate = ResolveMeasurementSnap(hit, MeasurementSnapKind::Edge,
                                                 projection, kViewport,
                                                 projected->screenPixels, 1.0);
  ASSERT_TRUE(candidate);
  EXPECT_NEAR(glm::length(candidate->worldPosition - edgePoint), 0.0, 1.0e-12);
}

TEST(BimMeasurementSnappingTests, InfiniteReverseZCameraMakesFinitePickRay) {
  glm::dmat4 projection(0.0);
  projection[0][0] = 1.0;
  projection[1][1] = 1.0;
  projection[2][3] = -1.0;
  projection[3][2] = 0.1;
  const glm::dvec3 point(1.4, 0.7, -5.0);
  const auto projected = ProjectMeasurementPoint(projection, kViewport, point);
  ASSERT_TRUE(projected);
  const auto ray = MakeMeasurementPickRay(glm::inverse(projection), kViewport,
                                           projected->screenPixels);
  ASSERT_TRUE(ray);
  EXPECT_NEAR(ray->origin.z, -0.1, 1.0e-12);
  const glm::dvec3 hit = ray->origin + ray->direction *
      ((point.z - ray->origin.z) / ray->direction.z);
  EXPECT_NEAR(glm::length(hit - point), 0.0, 1.0e-12);
}

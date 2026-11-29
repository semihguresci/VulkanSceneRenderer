#include "Container/geometry/GltfModelLoader.h"
#include "Container/geometry/IfcTessellatedLoader.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"
#include "Container/renderer/bim/ViewportMeasurementAngle.h"
#include "Container/renderer/bim/ViewportMeasurementUnits.h"
#include "Container/utility/GltfSceneInstancing.h"

#include <gtest/gtest.h>
#include <glm/gtc/matrix_transform.hpp>

#include <array>
#include <algorithm>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <limits>
#include <numbers>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
using container::renderer::ProjectMeasurementSegment;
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
    EXPECT_FALSE(vertex->worldEdge);
    EXPECT_FALSE(vertex->worldFace);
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
  ASSERT_TRUE(edge->worldEdge);
  EXPECT_EQ(*edge->worldEdge, (std::array{hit.triangle[0], hit.triangle[1]}));
  EXPECT_FALSE(edge->worldFace);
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
  EXPECT_EQ(snapMidpoint->worldEdge, edge->worldEdge);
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
  ASSERT_TRUE(candidate->worldEdge);
  EXPECT_EQ(*candidate->worldEdge, (std::array{hit.triangle[0], hit.triangle[1]}));

  EXPECT_FALSE(ProjectMeasurementPoint(projection, kViewport, hit.triangle[0]));
  const auto visibleEdge = ProjectMeasurementSegment(projection, kViewport,
                                                      hit.triangle[0], hit.triangle[1]);
  ASSERT_TRUE(visibleEdge);
  EXPECT_NEAR(visibleEdge->front().screenPixels.x, 0.0, 1.0e-12);
  const auto end = ProjectMeasurementPoint(projection, kViewport, hit.triangle[1]);
  ASSERT_TRUE(end);
  EXPECT_EQ(visibleEdge->back().screenPixels, end->screenPixels);
}

TEST(BimMeasurementSnappingTests, PickedGeometryMeasuresRotatedScaledEdgesAndFacesInWorldSpace) {
  using namespace container::renderer;
  const std::array triangle{glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(0, 1, 0)};
  const glm::dmat4 plain = glm::translate(glm::dmat4(1.0), glm::dvec3(-1, 0, -4));
  const glm::dmat4 rotated = glm::scale(
      glm::rotate(glm::translate(glm::dmat4(1.0), glm::dvec3(1, 0, -4)),
                  std::numbers::pi_v<double> / 2.0, glm::dvec3(0, 1, 0)),
      glm::dvec3(2, 1, 0.5));
  const glm::dmat4 projection(container::math::orthoRH_ReverseZ(
      -4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 100.0f));
  const glm::dmat4 view = glm::lookAt(glm::dvec3(5, 2, 3), glm::dvec3(0, 0, -4), glm::dvec3(0, 1, 0));
  const glm::dmat4 viewProjection = projection * view;
  std::array<MeasurementSnapPoint, 2> faces;
  std::array<MeasurementSnapPoint, 2> edges;
  const std::array placements{plain, rotated};
  for (size_t index = 0; index < placements.size(); ++index) {
    const auto& placement = placements[index];
    const auto facePoint = glm::dvec3(placement * glm::dvec4(0.25, 0.25, 0, 1));
    const auto faceCursor = ProjectMeasurementPoint(viewProjection, kViewport, facePoint);
    ASSERT_TRUE(faceCursor);
    const auto ray = MakeMeasurementPickRay(glm::inverse(viewProjection), kViewport, faceCursor->screenPixels);
    ASSERT_TRUE(ray);
    const auto hit = IntersectMeasurementTriangle(ray->origin, ray->direction, triangle, placement);
    ASSERT_TRUE(hit);
    const auto face = ResolveMeasurementSnap(*hit, MeasurementSnapKind::FaceInterior,
        viewProjection, kViewport, faceCursor->screenPixels, 1.0);
    ASSERT_TRUE(face && face->worldFace);
    EXPECT_FALSE(face->worldEdge);
    EXPECT_EQ(*face->worldFace, hit->triangle);
    faces[index] = *face;

    const auto edgePoint = glm::dvec3(placement * glm::dvec4(0.5, 0, 0, 1));
    const auto edgeCursor = ProjectMeasurementPoint(viewProjection, kViewport, edgePoint);
    ASSERT_TRUE(edgeCursor);
    const auto edge = ResolveMeasurementSnap(*hit, MeasurementSnapKind::Edge,
        viewProjection, kViewport, edgeCursor->screenPixels, 1.0);
    ASSERT_TRUE(edge && edge->worldEdge);
    EXPECT_EQ(*edge->worldEdge, (std::array{hit->triangle[0], hit->triangle[1]}));
    edges[index] = *edge;
  }
  const auto edgeAngle = MeasureViewportEdgeAngle(*edges[0].worldEdge, *edges[1].worldEdge);
  const auto faceAngle = MeasureViewportFaceAngle(*faces[0].worldFace, *faces[1].worldFace);
  ASSERT_TRUE(edgeAngle && faceAngle);
  EXPECT_NEAR(edgeAngle->radians, std::numbers::pi_v<double> / 2.0, 1.0e-12);
  EXPECT_NEAR(faceAngle->radians, std::numbers::pi_v<double> / 2.0, 1.0e-12);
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

namespace {

struct ImportedRulerTriangle {
  std::string occurrence;
  std::array<glm::dvec3, 3> vertices;
  glm::dmat4 placement;
};

constexpr float kRulerImportScale = 2.0f;

std::filesystem::path RulerFixture(const char* name) {
  return std::filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
         "fixtures" / "measurement" / name;
}

void VerifyImportedRuler(std::span<const ImportedRulerTriangle> triangles,
                         double metersPerRendererUnit) {
  using namespace container::renderer;
  const std::array expected{glm::dvec3(1, 1, -2), glm::dvec3(4, 1, -2), glm::dvec3(4, 5, -2)};
  const std::array names{"Anchor A", "Anchor B", "Anchor C"};
  const std::array risingEdges{
      std::array{glm::dvec3(0.75, 0.75, -2), glm::dvec3(1, 1.5, -2)},
      std::array{glm::dvec3(3.5, 0.875, -2), glm::dvec3(4, 1.25, -2)}};
  const glm::dmat4 projection(container::math::orthoRH_ReverseZ(
      -8.0f, 8.0f, -8.0f, 8.0f, 0.1f, 100.0f));
  const auto view = glm::lookAt(glm::dvec3(5, 6, 16), glm::dvec3(5, 6, -4), glm::dvec3(0, 1, 0));
  const auto viewProjection = projection * view;
  const auto inverseViewProjection = glm::inverse(viewProjection);
  std::array<glm::dvec3, 3> points;
  std::array<std::array<glm::dvec3, 2>, 2> edges;
  std::array<std::array<glm::dvec3, 3>, 2> faces;
  for (size_t index = 0; index < expected.size(); ++index) {
    SCOPED_TRACE(names[index]);
    const glm::dvec3 expectedWorld = expected[index] * double(kRulerImportScale);
    const auto pixel = ProjectMeasurementPoint(viewProjection, kViewport, expectedWorld);
    ASSERT_TRUE(pixel);
    const auto ray = MakeMeasurementPickRay(inverseViewProjection, kViewport, pixel->screenPixels);
    ASSERT_TRUE(ray);

    std::optional<MeasurementSurfaceHit> nearest;
    std::string_view occurrence;
    for (const auto& triangle : triangles) {
      const auto hit = IntersectMeasurementTriangle(ray->origin, ray->direction,
                                                   triangle.vertices, triangle.placement);
      if (hit && (!nearest || hit->distance < nearest->distance)) {
        nearest = hit;
        occurrence = triangle.occurrence;
      }
    }
    ASSERT_TRUE(nearest);
    EXPECT_EQ(occurrence, names[index]);
    const auto snap = ResolveMeasurementSnap(*nearest, MeasurementSnapKind::HitPoint,
        viewProjection, kViewport, pixel->screenPixels, 12.0);
    ASSERT_TRUE(snap);
    EXPECT_LT(glm::length(snap->worldPosition - expectedWorld), 1e-5);
    EXPECT_FALSE(snap->worldEdge);
    EXPECT_FALSE(snap->worldFace);
    points[index] = snap->worldPosition;

    if (index < risingEdges.size()) {
      const auto face = ResolveMeasurementSnap(*nearest, MeasurementSnapKind::FaceInterior,
          viewProjection, kViewport, pixel->screenPixels, 1.0);
      ASSERT_TRUE(face && face->worldFace);
      EXPECT_EQ(*face->worldFace, nearest->triangle);
      faces[index] = *face->worldFace;

      const auto expectedStart = risingEdges[index][0] * double(kRulerImportScale);
      const auto expectedEnd = risingEdges[index][1] * double(kRulerImportScale);
      const auto edgePixel = ProjectMeasurementPoint(viewProjection, kViewport,
                                                      glm::mix(expectedStart, expectedEnd, 0.5));
      ASSERT_TRUE(edgePixel);
      const auto edge = ResolveMeasurementSnap(*nearest, MeasurementSnapKind::Edge,
          viewProjection, kViewport, edgePixel->screenPixels, 1.0);
      ASSERT_TRUE(edge && edge->worldEdge);
      const auto& [start, end] = *edge->worldEdge;
      const double errorForward = glm::length(start - expectedStart) + glm::length(end - expectedEnd);
      const double errorBackward = glm::length(start - expectedEnd) + glm::length(end - expectedStart);
      EXPECT_LT(std::min(errorForward, errorBackward), 1e-5);
      edges[index] = *edge->worldEdge;
    }
  }

  const std::array chain{points[0], points[1], points[1], points[2]};
  const auto ruler = MeasureViewportRuler(chain, metersPerRendererUnit);
  ASSERT_TRUE(ruler);
  ASSERT_EQ(ruler->segments.size(), 3u);
  constexpr double tolerance = 1e-5;
  EXPECT_NEAR(ruler->segments[0].distance, 3.0, tolerance);
  EXPECT_DOUBLE_EQ(ruler->segments[1].distance, 0.0);
  EXPECT_DOUBLE_EQ(ruler->segments[1].horizontalDistance, 0.0);
  EXPECT_DOUBLE_EQ(ruler->segments[1].elevationDelta, 0.0);
  EXPECT_NEAR(ruler->segments[2].distance, 4.0, tolerance);
  EXPECT_NEAR(ruler->segments[2].horizontalDistance, 0.0, tolerance);
  EXPECT_NEAR(ruler->segments[2].elevationDelta, 4.0, tolerance);
  EXPECT_NEAR(ruler->total.distance, 7.0, tolerance);
  EXPECT_NEAR(ruler->total.horizontalDistance, 3.0, tolerance);
  EXPECT_NEAR(ruler->total.elevationDelta, 4.0, tolerance);
  EXPECT_NEAR(ruler->endpointSpan.distance, 5.0, tolerance);
  EXPECT_NEAR(ruler->endpointSpan.horizontalDistance, 3.0, tolerance);
  EXPECT_NEAR(ruler->endpointSpan.elevationDelta, 4.0, tolerance);
  const auto centimeters = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Centimeters, true);
  const auto millimeters = GetMeasurementDisplayUnits(MeasurementDisplayUnit::Millimeters, true);
  EXPECT_NEAR(ruler->endpointSpan.distance * centimeters.multiplier, 500.0, tolerance * 100.0);
  EXPECT_NEAR(ruler->endpointSpan.distance * millimeters.multiplier, 5000.0, tolerance * 1000.0);
  EXPECT_NEAR(ruler->endpointSpan.distance, 5.0, tolerance);

  const auto edgeAngle = MeasureViewportEdgeAngle(edges[0], edges[1]);
  const auto faceAngle = MeasureViewportFaceAngle(faces[1], faces[0]);
  ASSERT_TRUE(edgeAngle && faceAngle);
  EXPECT_NEAR(edgeAngle->radians, std::atan2(0.75, 0.25) - std::atan2(0.375, 0.5), tolerance);
  EXPECT_NEAR(faceAngle->radians, 0.0, tolerance);
}

TEST(BimMeasurementSnappingTests, ImportedGltfMetreRulerUsesScaledOccurrences) {
  const auto model = container::geometry::gltf::LoadModelWithSource(RulerFixture("ruler-metres.gltf").string());
  ASSERT_EQ(model.model.primitiveRanges().size(), 1u);
  const std::array materials{0u};
  const auto graph = container::scene::BuildGltfSceneHierarchy(model.gltfModel, model.instancing,
      materials, glm::scale(glm::mat4(1.0f), glm::vec3(kRulerImportScale)));
  ASSERT_EQ(graph.renderableNodes().size(), 3u);
  std::vector<ImportedRulerTriangle> triangles;
  for (const uint32_t id : graph.renderableNodes()) {
    const auto* node = graph.getNode(id);
    ASSERT_NE(node, nullptr);
    const auto* occurrence = graph.getNode(node->parent);
    ASSERT_NE(occurrence, nullptr);
    ASSERT_EQ(node->primitiveIndex, 0u);
    const auto& range = model.model.primitiveRanges().front();
    ASSERT_EQ(range.indexCount, 3u);
    ImportedRulerTriangle triangle{.occurrence = occurrence->name, .placement = glm::dmat4(node->worldTransform)};
    for (size_t corner = 0; corner < triangle.vertices.size(); ++corner) {
      const auto vertex = model.model.indices().at(range.firstIndex + corner);
      triangle.vertices[corner] = glm::dvec3(model.model.vertices().at(vertex).position);
    }
    triangles.push_back(std::move(triangle));
  }
  VerifyImportedRuler(triangles, 1.0 / kRulerImportScale);
}

TEST(BimMeasurementSnappingTests, ImportedIfcMillimetreRulerUsesMappedPlacements) {
  const auto model = container::geometry::ifc::LoadFromFile(RulerFixture("ruler-millimetres.ifc"),
                                                            kRulerImportScale);
  ASSERT_EQ(model.elements.size(), 3u);
  ASSERT_EQ(model.meshRanges.size(), 1u);
  ASSERT_TRUE(model.unitMetadata.hasMetersPerUnit);
  EXPECT_NEAR(model.unitMetadata.metersPerUnit, 0.001, 1e-9);
  ASSERT_TRUE(model.semanticUnitContext);
  ASSERT_TRUE(model.semanticUnitContext->metersPerImportedUnit);
  const auto& range = model.meshRanges.front();
  ASSERT_EQ(range.indexCount, 3u);
  std::vector<ImportedRulerTriangle> triangles;
  for (const auto& occurrence : model.elements) {
    ASSERT_EQ(occurrence.meshId, range.meshId);
    ImportedRulerTriangle triangle{.occurrence = occurrence.displayName,
                                  .placement = glm::dmat4(occurrence.transform)};
    for (size_t corner = 0; corner < triangle.vertices.size(); ++corner) {
      const auto vertex = model.indices.at(range.firstIndex + corner);
      triangle.vertices[corner] = glm::dvec3(model.vertices.at(vertex).position);
    }
    triangles.push_back(std::move(triangle));
  }
  VerifyImportedRuler(triangles, *model.semanticUnitContext->metersPerImportedUnit);
}

TEST(BimMeasurementSnappingTests, ImportedIfcSurfacesRetainTopologyAcrossMaterialAndCache) {
  using namespace container::renderer;
  const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto directory = std::filesystem::temp_directory_path() /
      ("container-measurement-surface-" + std::to_string(nonce));
  struct RemoveCache {
    std::filesystem::path directory;
    ~RemoveCache() {
      std::error_code error;
      std::filesystem::remove_all(directory, error);
    }
  } cleanup{directory};
  const auto prepare = [&] {
    return BimManager::prepareScene(RulerFixture("surface-shells.ifc").string(),
        kRulerImportScale, {}, {}, {}, {}, true, directory);
  };
  const auto cold = prepare();
  const auto warm = prepare();
  using container::util::DerivedAssetCacheStatus;
  EXPECT_EQ(cold.derivedCache.status, DerivedAssetCacheStatus::Miss);
  EXPECT_EQ(warm.derivedCache.status, DerivedAssetCacheStatus::Hit);
  EXPECT_GT(warm.derivedCache.bytesRead, 0u);
  EXPECT_EQ(cold.model.indices, warm.model.indices);
  ASSERT_FALSE(cold.model.topologyVertexIds.empty());
  EXPECT_EQ(cold.model.topologyVertexIds, warm.model.topologyVertexIds);

  struct ExpectedSurface {
    std::string_view name;
    size_t drawRows;
    size_t faces;
    size_t loops;
  };
  const std::array expected{
      ExpectedSurface{"Colored Box A", 2, 12, 0},
      ExpectedSurface{"Colored Box B", 2, 12, 0},
      ExpectedSurface{"Missing Face Box", 1, 10, 1},
      ExpectedSurface{"Open Frame", 1, 8, 2},
      ExpectedSurface{"Extruded Box", 1, 12, 0},
      ExpectedSurface{"Faceted BRep Box", 1, 12, 0}};
  std::array<uint32_t, 2> mappedOccurrenceIds{};
  std::array<std::vector<MeasurementSurfaceTriangle>, 2> mappedBoxes;
  for (const auto* prepared : {&cold, &warm}) {
    ASSERT_EQ(prepared->model.elements.size(), 8u);
    for (const auto &surface : expected) {
      SCOPED_TRACE(surface.name);
      std::vector<MeasurementSurfaceTriangle> triangles;
      size_t drawRows = 0;
      uint32_t occurrenceId = 0;
      for (const auto &element : prepared->model.elements) {
        if (element.displayName != surface.name) continue;
        if (drawRows == 0) occurrenceId = element.surfaceOccurrenceId;
        EXPECT_EQ(element.surfaceOccurrenceId, occurrenceId);
        ++drawRows;
        const auto range = std::ranges::find(prepared->model.meshRanges, element.meshId,
            &container::geometry::dotbim::MeshRange::meshId);
        ASSERT_NE(range, prepared->model.meshRanges.end());
        AppendMeasurementSurfaceTriangles(triangles, prepared->model.vertices,
            prepared->model.indices, range->firstIndex, range->indexCount, range->firstIndex,
            glm::dmat4(element.transform), prepared->model.indices,
            prepared->model.topologyVertexIds);
      }
      ASSERT_EQ(drawRows, surface.drawRows);
      ASSERT_EQ(triangles.size(), surface.faces);
      const uint32_t faceId = triangles.front().id;
      const glm::dvec3 centroid = (triangles.front().worldPositions[0] +
          triangles.front().worldPositions[1] + triangles.front().worldPositions[2]) / 3.0;
      const auto &corners = triangles.front().worldPositions;
      const auto normal = glm::normalize(glm::cross(corners[1] - corners[0], corners[2] - corners[0]));
      const auto hit = IntersectMeasurementTriangle(centroid + normal, -normal, corners,
          glm::dmat4(1.0));
      ASSERT_TRUE(hit);
      EXPECT_NEAR(glm::length(hit->worldPosition - centroid), 0.0, 1.0e-10);
      if (surface.drawRows == 2) {
        EXPECT_NE(occurrenceId, 0u);
        const size_t box = surface.name == "Colored Box A" ? 0u : 1u;
        mappedOccurrenceIds[box] = occurrenceId;
        mappedBoxes[box] = triangles;
      }
      const MeasurementSurfaceTopology topology(std::move(triangles));
      const bool open = surface.loops != 0;
      const auto selection = topology.pick(faceId, MeasurementSurfacePickMode::Shell,
          open ? MeasurementSurfaceFilter::OpenOnly : MeasurementSurfaceFilter::ClosedOnly, 30.0);
      EXPECT_EQ(selection.size(), surface.faces);
      const auto report = topology.analyze(selection);
      EXPECT_EQ(report.selectedComponents, 1u);
      EXPECT_EQ(report.boundaryLoops, surface.loops);
      EXPECT_EQ(report.sourceOpenComponents, open ? 1u : 0u);
      EXPECT_EQ(report.sourceClosedComponents, open ? 0u : 1u);
      EXPECT_EQ(report.sourceNonManifoldComponents, 0u);
      EXPECT_TRUE(topology.pick(faceId, MeasurementSurfacePickMode::Triangle,
          open ? MeasurementSurfaceFilter::ClosedOnly : MeasurementSurfaceFilter::OpenOnly,
          30.0).empty());
    }
  }
  EXPECT_NE(mappedOccurrenceIds[0], mappedOccurrenceIds[1]);
  ASSERT_EQ(mappedBoxes[0].size(), mappedBoxes[1].size());
  for (size_t i = 0; i < mappedBoxes[0].size(); ++i) {
    EXPECT_EQ(mappedBoxes[0][i].id, mappedBoxes[1][i].id);
    EXPECT_EQ(mappedBoxes[0][i].vertexIds, mappedBoxes[1][i].vertexIds);
    for (size_t corner = 0; corner < 3; ++corner) {
      const auto &a = mappedBoxes[0][i].worldPositions[corner];
      const auto &b = mappedBoxes[1][i].worldPositions[corner];
      EXPECT_NEAR(b.x, 6.0 + 2.0 * a.x, 1e-6);
      EXPECT_NEAR(b.y, 1.0 + 0.5 * a.y, 1e-6);
      EXPECT_NEAR(b.z, a.z, 1e-6);
    }
  }
}

} // namespace

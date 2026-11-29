#include "Container/renderer/bim/MeasurementSolidVolume.h"
#include "Container/renderer/bim/MeasurementSurfaceTopology.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <numeric>
#include <utility>

namespace container::renderer {
namespace {

using Status = MeasurementSolidVolumeStatus;
using Corners = std::array<uint32_t, 3>;

constexpr std::array kCube{
    glm::dvec3(0, 0, 0), glm::dvec3(1, 0, 0), glm::dvec3(1, 1, 0), glm::dvec3(0, 1, 0),
    glm::dvec3(0, 0, 1), glm::dvec3(1, 0, 1), glm::dvec3(1, 1, 1), glm::dvec3(0, 1, 1),
};
constexpr std::array kCubeFaces{
    Corners{0, 3, 2}, Corners{0, 2, 1}, Corners{4, 5, 6}, Corners{4, 6, 7},
    Corners{0, 1, 5}, Corners{0, 5, 4}, Corners{1, 2, 6}, Corners{1, 6, 5},
    Corners{2, 3, 7}, Corners{2, 7, 6}, Corners{3, 0, 4}, Corners{3, 4, 7},
};

struct Source {
  void add(std::span<const glm::dvec3> vertices, std::span<const Corners> faces) {
    for (const auto &indices : faces) {
      triangles.push_back({static_cast<uint32_t>(triangles.size()),
          {vertexBase + indices[0], vertexBase + indices[1], vertexBase + indices[2]},
          {vertices[indices[0]], vertices[indices[1]], vertices[indices[2]]}});
    }
    vertexBase += static_cast<uint32_t>(vertices.size());
  }

  void addBox(glm::dvec3 origin, glm::dvec3 dimensions) {
    auto points = kCube;
    for (auto &point : points) point = origin + point * dimensions;
    add(points, kCubeFaces);
  }

  MeasurementSolidVolumeReport measure() const {
    std::vector<uint32_t> ids;
    for (const auto &triangle : triangles) ids.push_back(triangle.id);
    return MeasureSelectedSolidVolume(MeasurementSurfaceTopology(triangles), ids);
  }

  std::vector<MeasurementSurfaceTriangle> triangles;
  uint32_t vertexBase{};
};

void ExpectVolume(const MeasurementSolidVolumeEntry &entry, double expected, size_t cavities = 0) {
  ASSERT_EQ(entry.status, Status::Valid);
  ASSERT_TRUE(entry.materialVolumeWorld);
  EXPECT_NEAR(*entry.materialVolumeWorld, expected, 1e-10);
  EXPECT_EQ(entry.cavityCount, cavities);
}

TEST(MeasurementSolidVolume, MeasuresNonuniformBoxAtLargeOriginAndNormalizesMirroredWinding) {
  for (const double sign : {1.0, -1.0}) {
    Source source;
    source.addBox({1e12, -1e12, 1e12}, {sign * 2.0, 3.0, 4.0});
    // An isolated face reversal requires local repair in addition to the
    // whole-shell mirror normalization.
    auto &face = source.triangles[3];
    std::swap(face.worldPositions[1], face.worldPositions[2]);
    std::swap(face.vertexIds[1], face.vertexIds[2]);
    const auto report = source.measure();
    ASSERT_EQ(report.entries.size(), 1u);
    ExpectVolume(report.entries.front(), 24.0);
    EXPECT_TRUE(report.offendingEdges.empty());
  }
}

TEST(MeasurementSolidVolume, MeasuresTetrahedronInsteadOfItsBoundingBox) {
  Source source;
  const std::array points{glm::dvec3(0, 0, 0), glm::dvec3(2, 0, 0),
                          glm::dvec3(0, 3, 0), glm::dvec3(0, 0, 4)};
  const std::array faces{Corners{0, 2, 1}, Corners{0, 1, 3}, Corners{0, 3, 2}, Corners{1, 2, 3}};
  source.add(points, faces);
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 1u);
  ExpectVolume(report.entries.front(), 4.0);
  EXPECT_TRUE(report.offendingEdges.empty());
}

TEST(MeasurementSolidVolume, NestingSubtractsCavityAndReportsASeparateIslandAndSolids) {
  Source source;
  source.addBox({1, 1, 1}, {1, 1, 1}); // Inner boundary deliberately first.
  source.addBox({5, 0, 0}, {2, 2, 2});
  source.addBox({0, 0, 0}, {3, 3, 3});
  source.addBox({1.25, 1.25, 1.25}, {0.5, 0.5, 0.5});
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 3u);
  EXPECT_EQ(report.entries[0].seedFace, 12u);
  ExpectVolume(report.entries[0], 8.0);
  EXPECT_EQ(report.entries[1].seedFace, 24u);
  ExpectVolume(report.entries[1], 26.0, 1);
  EXPECT_EQ(report.entries[2].seedFace, 36u);
  ExpectVolume(report.entries[2], 0.125);
  EXPECT_TRUE(report.offendingEdges.empty());
}

TEST(MeasurementSolidVolume, OpenBoxAndSheetRetainAreaAndIdentifyBoundaryEdges) {
  Source source;
  source.add(kCube, std::span{kCubeFaces}.first(10));
  source.add(kCube, std::span{kCubeFaces}.first(2));
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 2u);
  EXPECT_EQ(report.entries[0].status, Status::Open);
  EXPECT_EQ(report.entries[1].status, Status::Open);
  EXPECT_FALSE(report.entries[0].materialVolumeWorld);
  EXPECT_FALSE(report.entries[1].materialVolumeWorld);
  EXPECT_EQ(report.offendingEdges.size(), 8u);

  const MeasurementSurfaceTopology topology(source.triangles);
  const auto sheet = topology.analyze(std::array<uint32_t, 2>{10, 11});
  EXPECT_NEAR(sheet.surfaceArea, 1.0, 1e-12);
}

TEST(MeasurementSolidVolume, NonManifoldEdgeAndNonOrientableShellReportSpecificFailures) {
  Source source;
  source.addBox({0, 0, 0}, {1, 1, 1});
  auto duplicatedFace = source.triangles.front();
  duplicatedFace.id = 12;
  source.triangles.push_back(duplicatedFace);
  const auto nonManifold = source.measure();
  ASSERT_EQ(nonManifold.entries.size(), 1u);
  EXPECT_EQ(nonManifold.entries.front().status, Status::NonManifold);
  EXPECT_FALSE(nonManifold.entries.front().materialVolumeWorld);
  EXPECT_EQ(nonManifold.offendingEdges.size(), 3u);

  // The six-vertex triangulation of the projective plane has two faces per
  // edge and a single cyclic link per vertex, but no consistent winding.
  Source projectivePlane;
  const std::array points{glm::dvec3(0, 0, 0), glm::dvec3(2, 0, 0), glm::dvec3(0, 2, 0),
                          glm::dvec3(0, 0, 2), glm::dvec3(1, 1, 3), glm::dvec3(3, 1, 1)};
  const std::array faces{
      Corners{0, 1, 2}, Corners{0, 1, 3}, Corners{0, 2, 4}, Corners{0, 3, 5}, Corners{0, 4, 5},
      Corners{1, 2, 5}, Corners{1, 3, 4}, Corners{1, 4, 5}, Corners{2, 3, 4}, Corners{2, 3, 5}};
  projectivePlane.add(points, faces);
  const auto nonOrientable = projectivePlane.measure();
  ASSERT_EQ(nonOrientable.entries.size(), 1u);
  EXPECT_EQ(nonOrientable.entries.front().status, Status::NonOrientable);
  EXPECT_FALSE(nonOrientable.entries.front().materialVolumeWorld);
  EXPECT_FALSE(nonOrientable.offendingEdges.empty());
}

TEST(MeasurementSolidVolume, IntersectionsInvalidateOnlyAffectedSolidShells) {
  Source source;
  auto twisted = kCube;
  twisted[6] = {-0.2, -0.2, 0.3};
  source.add(twisted, kCubeFaces);
  source.addBox({-0.3, 0.25, 0.25}, {0.6, 0.5, 1.5});
  source.addBox({10, 0, 0}, {2, 2, 2});
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 3u);
  EXPECT_EQ(report.entries[0].status, Status::SelfIntersection);
  EXPECT_EQ(report.entries[1].status, Status::ShellContact);
  EXPECT_FALSE(report.entries[0].materialVolumeWorld);
  EXPECT_FALSE(report.entries[1].materialVolumeWorld);
  ExpectVolume(report.entries[2], 8.0);
  EXPECT_FALSE(report.offendingEdges.empty());
}

TEST(MeasurementSolidVolume, TouchingShellsCannotFormAnUnambiguousCavity) {
  Source source;
  source.addBox({0, 0, 0}, {3, 3, 3});
  source.addBox({0, 1, 1}, {1, 1, 1});
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 2u);
  for (const auto &entry : report.entries) {
    EXPECT_EQ(entry.status, Status::ShellContact);
    EXPECT_FALSE(entry.materialVolumeWorld);
  }
  EXPECT_FALSE(report.offendingEdges.empty());
}

TEST(MeasurementSolidVolume, ConcaveBoundsDoNotMakeAnOutsideInvalidShellACavity) {
  Source source;
  const std::array outline{glm::dvec3(0, 0, 0), glm::dvec3(2, 0, 0), glm::dvec3(2, 1, 0),
                           glm::dvec3(1, 1, 0), glm::dvec3(1, 2, 0), glm::dvec3(0, 2, 0)};
  std::vector<glm::dvec3> prism(outline.begin(), outline.end());
  for (const auto &point : outline) prism.push_back(point + glm::dvec3(0, 0, 1));
  std::vector<Corners> prismFaces;
  for (uint32_t corner = 1; corner < 5; ++corner) {
    prismFaces.push_back({0, corner + 1, corner});
    prismFaces.push_back({6, corner + 6, corner + 7});
  }
  for (uint32_t corner = 0; corner < 6; ++corner) {
    const uint32_t next = (corner + 1) % 6;
    prismFaces.push_back({corner, next, next + 6});
    prismFaces.push_back({corner, next + 6, corner + 6});
  }
  source.add(prism, prismFaces);
  auto twisted = kCube;
  twisted[6] = {-0.2, -0.2, 0.3};
  for (auto &point : twisted) point = glm::dvec3(1.4, 1.4, 0.3) + point * 0.3;
  source.add(twisted, kCubeFaces);
  source.addBox({1.25, 1.25, 0.15}, {0.6, 0.6, 0.6});
  const auto report = source.measure();
  ASSERT_EQ(report.entries.size(), 3u);
  ExpectVolume(report.entries[0], 3.0);
  EXPECT_EQ(report.entries[1].status, Status::SelfIntersection);
  EXPECT_FALSE(report.entries[1].materialVolumeWorld);
  EXPECT_EQ(report.entries[2].status, Status::IndeterminateContainment);
  EXPECT_FALSE(report.entries[2].materialVolumeWorld);
}

TEST(MeasurementSolidVolume, RepairsOnlySourceSeamsAndReportsMissingSelectedFaces) {
  Source source;
  source.addBox({0, 0, 0}, {1, 1, 1});
  source.triangles[0].vertexIds[0] = 44;
  auto ids = std::array<uint32_t, 14>{};
  std::iota(ids.begin(), ids.begin() + 12, 0u);
  ids[13] = 1200;
  const auto report = MeasureSelectedSolidVolume(MeasurementSurfaceTopology(source.triangles), ids);
  ASSERT_EQ(report.entries.size(), 2u);
  ExpectVolume(report.entries[0], 1.0);
  EXPECT_EQ(report.entries[1].seedFace, 1200u);
  EXPECT_EQ(report.entries[1].status, Status::UnavailableFace);
  EXPECT_FALSE(report.entries[1].materialVolumeWorld);
}

TEST(MeasurementSolidVolume, ExactSplitNormalSeamsCloseACompleteBoxWithoutChangingSourceTopology) {
  Source source;
  auto points = kCube;
  for (auto &point : points) point *= glm::dvec3(2, 3, 4);
  for (size_t side = 0; side < 6; ++side)
    source.add(points, std::span{kCubeFaces}.subspan(side * 2, 2));
  std::array<uint32_t, 12> ids{};
  std::iota(ids.begin(), ids.end(), 0u);
  const MeasurementSurfaceTopology topology(source.triangles);
  const auto report = MeasureSelectedSolidVolume(topology, ids);
  ASSERT_EQ(report.entries.size(), 1u);
  ExpectVolume(report.entries.front(), 24.0);
  EXPECT_EQ(report.matchedSeams, 12u);
  EXPECT_TRUE(report.offendingEdges.empty());
  EXPECT_EQ(topology.analyze(ids).selectedOpenComponents, 6u);

  // The additional touching face makes one edge seam ambiguous.
  const std::array extra{points[0], points[1], glm::dvec3(0, -2, -1)};
  const std::array<Corners, 1> extraFaces{Corners{0, 1, 2}};
  source.add(extra, extraFaces);
  const auto ambiguous = source.measure();
  EXPECT_EQ(ambiguous.matchedSeams, 11u);
  EXPECT_TRUE(std::ranges::none_of(ambiguous.entries, [](const auto& entry) {
    return entry.materialVolumeWorld.has_value();
  }));
  EXPECT_FALSE(ambiguous.offendingEdges.empty());
}

} // namespace
} // namespace container::renderer
